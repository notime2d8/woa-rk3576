/*
 * Host tests for rk806pwrkey's gesture.h (1.0.0.15).
 *   cc -std=c11 -Wall -Wextra -Werror -I../src test_gesture.c -o test_gesture && ./test_gesture
 *
 * Part 1: every branch of PkgOnEdges / PkgOnPoll / PkgOnTimer / PkgRouteHold,
 * as tables.
 * Part 2: the edge pattern seen on the Vita Pro under 1.0.0.14 (December 2,
 * pk14-watch.txt): PWRON_RISE about 0.1 s after PWRON_FALL while the key is
 * still held, then another FALL/RISE pair every 1-3 s, the level (SYS_STS)
 * low throughout. 1.0.0.14 made each pair a tap; 1.0.0.15 must make the 5 s
 * hold one hold and no tap.
 * Part 3: a simulation of the key, the PMIC's INT_STS0 latch, the ISR, the
 * level poll and the hold check, with lost edges, glitch edge pairs inside
 * presses, failed I2C reads and a bus that returns zeros, over many random
 * key sequences. It checks the rule the driver exists for: a hold (a
 * shutdown) is decided only while the key is down and has been down, in one
 * press, for at least LongPressMs; that every press is exactly one tap or
 * one hold on a working bus, glitches or not; and that a real hold of 2.3 s
 * or more is always a hold.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gesture.h"

static int failures;
static int checks;
static int trace;

#define EXPECT(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        failures++; \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

static const char *
OpName(unsigned char op)
{
    static const char *names[] = { "?", "BEGIN", "TAP", "LOST", "START", "STOP", "HOLD", "RECORD", "CHKFAIL",
                                   "GRISE", "GFALL", "UP", "RESTART", "LVLREL", "POLLFAIL" };
    return op < sizeof(names) / sizeof(names[0]) ? names[op] : "?";
}

static void
Format(const PKG_RESULT *r, char *buf, size_t n)
{
    size_t o = 0;
    unsigned i;
    o += (size_t)snprintf(buf + o, n - o, "state %u ops", r->NewState);
    for (i = 0; i < r->Count && o < n; i++) {
        o += (size_t)snprintf(buf + o, n - o, " %s", OpName(r->Op[i]));
    }
    if (o < n) {
        snprintf(buf + o, n - o, " timer %u", r->TimerMs);
    }
}

/* ops as a 0-terminated list */
static int
Same(const PKG_RESULT *r, unsigned state, unsigned timer, const unsigned char *ops)
{
    unsigned i = 0;
    for (; ops[i] != 0; i++) {
        if (i >= r->Count || r->Op[i] != ops[i]) {
            return 0;
        }
    }
    return i == r->Count && r->NewState == state && (timer == (unsigned)-1 || r->TimerMs == timer);
}

static int
Has(const PKG_RESULT *r, unsigned char op)
{
    unsigned i;
    for (i = 0; i < r->Count; i++) {
        if (r->Op[i] == op) {
            return 1;
        }
    }
    return 0;
}

#define B PKG_OP_BEGIN_PRESS
#define T PKG_OP_TAP
#define L PKG_OP_LOST_RELEASE
#define S PKG_OP_START_TIMER
#define X PKG_OP_STOP_TIMER
#define H PKG_OP_HOLD
#define R PKG_OP_RECORD
#define F PKG_OP_CHECK_FAILED
#define GR PKG_OP_GLITCH_RISE
#define GF PKG_OP_GLITCH_FALL
#define U PKG_OP_UP_READ
#define RC PKG_OP_RESTART_CLOCK
#define LR PKG_OP_LEVEL_RELEASE
#define PF PKG_OP_POLL_FAILED
#define ANY ((unsigned)-1)

#define LU PKG_LEVEL_UNKNOWN
#define LP PKG_LEVEL_UP
#define LD PKG_LEVEL_DOWN

/* press facts: { GlitchRise, UpReads, GapMs } */
#define NOP     { 0, 0, 20 }
#define GLITCH  { 1, 0, 50 }

struct EdgeCase {
    const char *name;
    unsigned state;
    int fall, rise;
    unsigned level;
    PKG_PRESS press;
    unsigned newState, timer;
    unsigned char ops[8];
};

static const struct EdgeCase edgeCases[] = {
    /* from idle */
    { "press from idle", PK_IDLE, 1, 0, LD, NOP, PK_DOWN, PKG_POLL_MS, { B, S } },
    { "press from idle, level unreadable: still a press", PK_IDLE, 1, 0, LU, NOP, PK_DOWN, PKG_POLL_MS, { B, S } },
    { "press from idle, level already up (quick tap)", PK_IDLE, 1, 0, LP, NOP, PK_DOWN, PKG_POLL_MS, { B, S } },
    { "release with no press (driver started with the key down)", PK_IDLE, 0, 1, LP, NOP, PK_IDLE, ANY, { 0 } },
    { "release with no press, key reads down", PK_IDLE, 0, 1, LD, NOP, PK_IDLE, ANY, { 0 } },
    { "both edges from idle, key up: a tap", PK_IDLE, 1, 1, LP, NOP, PK_IDLE, ANY, { B, T, R, X } },
    { "both edges from idle, level unreadable: a tap", PK_IDLE, 1, 1, LU, NOP, PK_IDLE, ANY, { B, T, R, X } },
    { "both edges from idle, key down: a new press, its release a glitch", PK_IDLE, 1, 1, LD, NOP, PK_DOWN, PKG_POLL_MS, { B, S, GR } },
    /* in a press: release edges */
    { "release of a short press, key up: a tap", PK_DOWN, 0, 1, LP, NOP, PK_IDLE, ANY, { T, R, X } },
    { "release, level unreadable: a tap", PK_DOWN, 0, 1, LU, NOP, PK_IDLE, ANY, { T, R, X } },
    { "DEVICE: release edge with the key still down: a glitch, press goes on", PK_DOWN, 0, 1, LD, NOP, PK_DOWN, ANY, { GR, R } },
    { "release after the timer gave up, key up: a tap", PK_UNSURE, 0, 1, LP, NOP, PK_IDLE, ANY, { T, R, X } },
    { "release after the timer gave up, key down: start over, nothing reported", PK_UNSURE, 0, 1, LD, NOP, PK_DOWN, PKG_POLL_MS, { GR, L, B, S, R } },
    { "release edge, key down but unwatched 100 ms: start over, nothing reported", PK_DOWN, 0, 1, LD, { 0, 0, 100 }, PK_DOWN, PKG_POLL_MS, { GR, L, B, S, R } },
    { "release edge, key down, after an up read: start over", PK_DOWN, 0, 1, LD, { 0, 1, 20 }, PK_DOWN, PKG_POLL_MS, { GR, L, B, S, R } },
    { "both edges in a press, key up: a tap", PK_DOWN, 1, 1, LP, NOP, PK_IDLE, ANY, { T, R, X } },
    { "both edges in a press, unreadable: a tap", PK_DOWN, 1, 1, LU, NOP, PK_IDLE, ANY, { T, R, X } },
    { "both edges in a press, key down: a glitch pair (1.0.0.14 made it a tap)", PK_DOWN, 1, 1, LD, NOP, PK_DOWN, ANY, { GR, GF, R } },
    { "both edges, key down, unwatched 100 ms: start over, no tap", PK_DOWN, 1, 1, LD, { 0, 0, 100 }, PK_DOWN, PKG_POLL_MS, { GR, L, B, S, R } },
    { "both edges, key down, after an up read: start over", PK_DOWN, 1, 1, LD, { 0, 1, 20 }, PK_DOWN, PKG_POLL_MS, { GR, L, B, S, R } },
    { "both edges after the timer gave up, key down: start over", PK_UNSURE, 1, 1, LD, NOP, PK_DOWN, PKG_POLL_MS, { GR, L, B, S, R } },
    /* in a press: down edges */
    { "second down edge, unwatched 100 ms: release lost, start over", PK_DOWN, 1, 0, LD, { 0, 0, 100 }, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    { "second down edge, watched every 20 ms: any release under 75 ms, same press", PK_DOWN, 1, 0, LD, NOP, PK_DOWN, ANY, { GF, R } },
    { "DEVICE: down edge pairing a rejected release: same press", PK_DOWN, 1, 0, LD, GLITCH, PK_DOWN, ANY, { GF, R } },
    { "down edge after a glitch but key up: start over", PK_DOWN, 1, 0, LP, GLITCH, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    { "down edge after a glitch, unreadable: start over", PK_DOWN, 1, 0, LU, GLITCH, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    { "down edge after a glitch and an up read: start over", PK_DOWN, 1, 0, LD, { 1, 1, 50 }, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    { "down edge after a glitch, key unwatched 100 ms (failed reads): start over", PK_DOWN, 1, 0, LD, { 1, 0, 100 }, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    { "down edge after a glitch, watched every 75 ms: same press", PK_DOWN, 1, 0, LD, { 1, 0, 75 }, PK_DOWN, ANY, { GF, R } },
    { "down edge after a glitch, unwatched 76 ms: start over", PK_DOWN, 1, 0, LD, { 1, 0, 76 }, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    { "down edge after the timer gave up: start over", PK_UNSURE, 1, 0, LD, GLITCH, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    /* after a hold */
    { "release after a hold: nothing", PK_LONG_SENT, 0, 1, LP, NOP, PK_IDLE, ANY, { X } },
    { "release after a hold, unreadable: nothing", PK_LONG_SENT, 0, 1, LU, NOP, PK_IDLE, ANY, { X } },
    { "release edge after a hold, key down: a glitch", PK_LONG_SENT, 0, 1, LD, NOP, PK_LONG_SENT, ANY, { GR, R } },
    { "down edge after a hold, key down: a glitch, no second hold", PK_LONG_SENT, 1, 0, LD, NOP, PK_LONG_SENT, ANY, { GF, R } },
    { "down edge after a hold, key up: let go, nothing", PK_LONG_SENT, 1, 0, LP, NOP, PK_IDLE, ANY, { X } },
    { "down edge after a hold, unreadable: start over", PK_LONG_SENT, 1, 0, LU, NOP, PK_DOWN, PKG_POLL_MS, { L, B, S, R } },
    { "both edges after a hold, key up: nothing", PK_LONG_SENT, 1, 1, LP, NOP, PK_IDLE, ANY, { X } },
    { "both edges after a hold, key down: glitches", PK_LONG_SENT, 1, 1, LD, NOP, PK_LONG_SENT, ANY, { GR, GF, R } },
    { "no key edge", PK_DOWN, 0, 0, LU, NOP, PK_DOWN, ANY, { 0 } },
};

struct PollCase {
    const char *name;
    int inD0;
    unsigned state, held;
    int readOk, down;
    PKG_PRESS press;
    unsigned newState, timer;
    unsigned char ops[8];
};

static const struct PollCase pollCases[] = {
    { "down: poll again", 1, PK_DOWN, 300, 1, 1, NOP, PK_DOWN, PKG_POLL_MS, { S } },
    { "down near LongPressMs: timer for the rest", 1, PK_DOWN, 1980, 1, 1, NOP, PK_DOWN, 20, { S } },
    { "down, 30 ms left: a full poll", 1, PK_DOWN, 1970, 1, 1, NOP, PK_DOWN, 30, { S } },
    { "first up read: count it, poll again", 1, PK_DOWN, 300, 1, 0, NOP, PK_DOWN, PKG_POLL_MS, { U, S } },
    { "second up read: released, a tap", 1, PK_DOWN, 350, 1, 0, { 0, 1, 20 }, PK_IDLE, ANY, { LR, T, R } },
    { "up then down: the hold clock starts again", 1, PK_DOWN, 1900, 1, 1, { 0, 1, 20 }, PK_DOWN, PKG_POLL_MS, { RC, R, S } },
    { "read failed: no decision, mark the gap", 1, PK_DOWN, 300, 0, 0, NOP, PK_DOWN, PKG_POLL_MS, { PF, S } },
    { "read failed reading down: still no decision", 1, PK_DOWN, 300, 0, 1, NOP, PK_DOWN, PKG_POLL_MS, { PF, S } },
    { "not in D0: nothing", 0, PK_DOWN, 300, 1, 0, NOP, PK_DOWN, ANY, { 0 } },
    { "idle: nothing", 1, PK_IDLE, 300, 1, 0, NOP, PK_IDLE, ANY, { 0 } },
    { "after a hold: nothing", 1, PK_LONG_SENT, 300, 1, 0, NOP, PK_LONG_SENT, ANY, { 0 } },
    { "timer gave up: nothing", 1, PK_UNSURE, 300, 1, 0, NOP, PK_UNSURE, ANY, { 0 } },
    { "past LongPressMs: not a poll", 1, PK_DOWN, 2000, 1, 0, NOP, PK_DOWN, ANY, { 0 } },
};

struct TimerCase {
    const char *name;
    int inD0;
    unsigned state, held, longMs;
    PKG_HOLD_CHECK check;
    unsigned newState, timer;
    unsigned char ops[8];
};

#define OK_DOWN   { 1, 1, 1, 0, 1 }
#define OK_UP     { 1, 0, 0, 0, 1 }

static const struct TimerCase timerCases[] = {
    { "confirmed hold", 1, PK_DOWN, 2000, 2000, OK_DOWN, PK_LONG_SENT, ANY, { H, R } },
    { "confirmed hold, late callback", 1, PK_DOWN, 2600, 2000, OK_DOWN, PK_LONG_SENT, ANY, { H, R } },
    { "key up, release lost: a tap", 1, PK_DOWN, 2000, 2000, OK_UP, PK_IDLE, ANY, { L, T, R } },
    { "first read up, second down: a tap", 1, PK_DOWN, 2000, 2000, { 1, 0, 1, 0, 1 }, PK_IDLE, ANY, { L, T, R } },
    { "first read down, second up: a tap", 1, PK_DOWN, 2000, 2000, { 1, 1, 0, 0, 1 }, PK_IDLE, ANY, { L, T, R } },
    { "read failed: no hold, look again", 1, PK_DOWN, 2000, 2000, { 0, 1, 1, 0, 1 }, PK_DOWN, PKG_CHECK_RETRY_MS, { F, R, S } },
    { "read failed at 5 s: give up", 1, PK_DOWN, 5000, 2000, { 0, 1, 1, 0, 1 }, PK_UNSURE, ANY, { F, R } },
    { "bus returns zeros (PWRON_KEY wrong): no hold", 1, PK_DOWN, 2000, 2000, { 1, 1, 1, 0, 0 }, PK_DOWN, PKG_CHECK_RETRY_MS, { F, R, S } },
    { "bus wrong at 5 s: give up", 1, PK_DOWN, 5100, 2000, { 1, 1, 1, 0, 0 }, PK_UNSURE, ANY, { F, R } },
    { "edge pending: let the ISR go first", 1, PK_DOWN, 2000, 2000, { 1, 1, 1, 1, 1 }, PK_DOWN, PKG_EDGE_RETRY_MS, { S } },
    { "edge pending at 5 s: give up", 1, PK_DOWN, 5000, 2000, { 1, 1, 1, 1, 1 }, PK_UNSURE, ANY, { 0 } },
    { "stale callback: poll on", 1, PK_DOWN, 300, 2000, OK_DOWN, PK_DOWN, PKG_POLL_MS, { S } },
    { "stale callback near the end: the rest", 1, PK_DOWN, 1990, 2000, OK_DOWN, PK_DOWN, 10, { S } },
    { "not in D0: nothing", 0, PK_DOWN, 2000, 2000, OK_DOWN, PK_DOWN, ANY, { 0 } },
    { "idle: nothing", 1, PK_IDLE, 2000, 2000, OK_DOWN, PK_IDLE, ANY, { 0 } },
    { "after a hold: nothing (one hold per press)", 1, PK_LONG_SENT, 4000, 2000, OK_DOWN, PK_LONG_SENT, ANY, { 0 } },
    { "timer gave up: nothing", 1, PK_UNSURE, 4000, 2000, OK_DOWN, PK_UNSURE, ANY, { 0 } },
    { "LongPressMs 0: nothing", 1, PK_DOWN, 2000, 0, OK_DOWN, PK_DOWN, ANY, { 0 } },
};

static void
TableTests(void)
{
    char buf[200];
    size_t i;

    for (i = 0; i < sizeof(edgeCases) / sizeof(edgeCases[0]); i++) {
        const struct EdgeCase *c = &edgeCases[i];
        PKG_RESULT r = PkgOnEdges(c->state, c->fall, c->rise, c->level, 2000, &c->press);
        Format(&r, buf, sizeof(buf));
        EXPECT(Same(&r, c->newState, c->timer, c->ops), "edges: %s -> %s", c->name, buf);
        EXPECT(PkgNeedsLevel(c->fall, c->rise) == (c->fall || c->rise), "needs level: %s", c->name);
        EXPECT(!Has(&r, PKG_OP_HOLD), "edges never hold: %s", c->name);
        /* A tap is never decided with the key reading down. */
        EXPECT(!(Has(&r, PKG_OP_TAP) && c->level == LD), "no tap while the key reads down: %s", c->name);
    }
    for (i = 0; i < sizeof(pollCases) / sizeof(pollCases[0]); i++) {
        const struct PollCase *c = &pollCases[i];
        PKG_RESULT r = PkgOnPoll(c->inD0, c->state, c->held, 2000, c->readOk, c->down, &c->press);
        Format(&r, buf, sizeof(buf));
        EXPECT(Same(&r, c->newState, c->timer, c->ops), "poll: %s -> %s", c->name, buf);
        EXPECT(!Has(&r, PKG_OP_HOLD), "polls never hold: %s", c->name);
    }
    for (i = 0; i < sizeof(timerCases) / sizeof(timerCases[0]); i++) {
        const struct TimerCase *c = &timerCases[i];
        PKG_RESULT r = PkgOnTimer(c->inD0, c->state, c->held, c->longMs, 5000, &c->check);
        Format(&r, buf, sizeof(buf));
        EXPECT(Same(&r, c->newState, c->timer, c->ops), "timer: %s -> %s", c->name, buf);
    }
    EXPECT(PkgTimerAction(1, PK_DOWN, 2000, 2000) == PKG_TIMER_CHECK, "check due at LongPressMs");
    EXPECT(PkgTimerAction(1, PK_DOWN, 1999, 2000) == PKG_TIMER_POLL, "poll before LongPressMs");
    EXPECT(PkgTimerAction(0, PK_DOWN, 2000, 2000) == PKG_TIMER_NONE, "nothing outside D0");
    EXPECT(PkgTimerAction(1, PK_LONG_SENT, 2000, 2000) == PKG_TIMER_NONE, "nothing after a hold");
    EXPECT(PkgTimerAction(1, PK_UNSURE, 2000, 2000) == PKG_TIMER_NONE, "nothing after giving up");
    EXPECT(PkgTimerAction(1, PK_DOWN, 2000, 0) == PKG_TIMER_NONE, "nothing with LongPressMs 0");
    EXPECT(PkgTimerNeedsCheck(1, PK_DOWN, 2000, 2000), "1.0.0.14 name still answers");
    EXPECT(PkgLevel(1, 0, 1) == LD, "level: PWRON_STS low, bus sane: down");
    EXPECT(PkgLevel(1, 1, 1) == LP, "level: PWRON_STS high: up");
    EXPECT(PkgLevel(0, 0, 1) == LU, "level: unreadable: unknown");
    EXPECT(PkgLevel(1, 0, 0) == LU, "level: bus check failed (zeros): unknown, never down");
    {
        PKG_PRESS np = NOP;
        PKG_RESULT a = PkgOnPoll(1, PK_DOWN, 300, 2000, 1, 1, &np);
        PKG_RESULT f = PkgOnPoll(1, PK_DOWN, 300, 2000, 0, 0, &np);
        PKG_RESULT u = PkgOnPoll(1, PK_DOWN, 300, 2000, 1, 0, &np);
        EXPECT(!PkgDecides(&a) && !PkgDecides(&f) && PkgDecides(&u), "log filter: only decisions");
    }
    EXPECT(PkgRouteHold(1) == PKG_ROUTE_SERVICE, "a waiting request takes the hold");
    EXPECT(PkgRouteHold(3) == PKG_ROUTE_SERVICE, "several waiting requests take the hold");
    EXPECT(PkgRouteHold(0) == PKG_ROUTE_SLEEP_BUTTON, "no request: the sleep button");
}

/* ------------------------------------------------------------ simulation */

static unsigned long long rng = 88172645463325252ULL;

static unsigned
Rand(unsigned n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (unsigned)(rng % n);
}

#define MAX_PRESSES 12
#define MAX_GLITCH  64
#define LONG_MS     2000
#define MAX_MS      5000
#define TICK_END    60000

struct Sim {
    /* the key */
    unsigned pressAt[MAX_PRESSES], releaseAt[MAX_PRESSES];
    unsigned presses;
    /* PMIC glitch edges (the key does not move): 1 = RISE, 2 = FALL */
    unsigned glitchAt[MAX_GLITCH];
    unsigned char glitchKind[MAX_GLITCH];
    unsigned glitches;
    /* faults */
    int loseEdgePct, readFailPct, zeroBusPct;
    /* the PMIC latch */
    int latchFall, latchRise;
    unsigned isrAt;             /* 0 = no ISR due */
    /* the driver */
    unsigned state;
    unsigned downTime;
    PKG_PRESS press;
    unsigned lastDown, maxGap;  /* the driver's down-read bookkeeping */
    unsigned timerAt;           /* 0 = stopped */
    unsigned holds, taps, holdsBad, tapsWhileDown;
    unsigned holdAt[16], tapAt[64];
    int lastLostEdge;
};

static int
KeyDown(const struct Sim *s, unsigned t)
{
    unsigned i;
    for (i = 0; i < s->presses; i++) {
        if (t >= s->pressAt[i] && t < s->releaseAt[i]) {
            return 1;
        }
    }
    return 0;
}

static int
PressAt(const struct Sim *s, unsigned t)
{
    unsigned i;
    for (i = 0; i < s->presses; i++) {
        if (t >= s->pressAt[i] && t < s->releaseAt[i]) {
            return (int)i;
        }
    }
    return -1;
}

static void
Trace(const struct Sim *s, const char *what, const PKG_RESULT *r, unsigned now, unsigned level)
{
    char buf[200];
    if (!trace || r == NULL) {
        return;
    }
    Format(r, buf, sizeof(buf));
    printf("  %6u %-6s key %d level %u state %u held %u -> %s\n", now, what, KeyDown(s, now), level, s->state,
           now - s->downTime, buf);
}

static void
Execute(struct Sim *s, const PKG_RESULT *r, unsigned now)
{
    unsigned i;
    for (i = 0; i < r->Count; i++) {
        switch (r->Op[i]) {
        case PKG_OP_BEGIN_PRESS:
            s->downTime = now;
            memset(&s->press, 0, sizeof(s->press));
            s->lastDown = now;
            s->maxGap = 0;
            break;
        case PKG_OP_TAP:
            if (s->taps < 64) {
                s->tapAt[s->taps] = now;
            }
            s->taps++;
            s->timerAt = 0;
            break;
        case PKG_OP_START_TIMER:
            /* Windows: whole 15.6 ms ticks, plus a passive-level work item's delay. */
            s->timerAt = now + ((r->TimerMs * 10 + 155) / 156) * 156 / 10 + Rand(9);
            break;
        case PKG_OP_STOP_TIMER: s->timerAt = 0; break;
        case PKG_OP_HOLD: {
            int p = PressAt(s, now);
            /* The rule: down now, and this one press has lasted LongPressMs. */
            if (p < 0 || now - s->pressAt[p] < LONG_MS) {
                s->holdsBad++;
            }
            if (s->holds < 16) {
                s->holdAt[s->holds] = now;
            }
            s->holds++;
            break;
        }
        case PKG_OP_GLITCH_RISE: s->press.GlitchRise = 1; break;
        case PKG_OP_GLITCH_FALL: s->press.GlitchRise = 0; break;
        case PKG_OP_UP_READ: s->press.UpReads++; break;
        case PKG_OP_RESTART_CLOCK: s->downTime = now; s->press.UpReads = 0; break;
        default: break;
        }
    }
    s->state = r->NewState;
}

static void
Latch(struct Sim *s, int fall, unsigned now)
{
    if (fall) {
        s->latchFall = 1;
    } else {
        s->latchRise = 1;
    }
    if (s->isrAt == 0) {
        s->isrAt = now + 1 + Rand(40);  /* GpioClx, a passive ISR, I2C */
    }
}

static void
Edge(struct Sim *s, int fall, unsigned now)
{
    /* Lose an edge now and then, but never two in a row. */
    if (!s->lastLostEdge && (int)Rand(100) < s->loseEdgePct) {
        s->lastLostEdge = 1;
        return;
    }
    s->lastLostEdge = 0;
    Latch(s, fall, now);
}

/* The driver's bookkeeping of sane "down" reads (PkNoteDown in driver.c). */
static void
NoteDown(struct Sim *s, unsigned now)
{
    if (now - s->lastDown > s->maxGap) {
        s->maxGap = now - s->lastDown;
    }
    s->lastDown = now;
}

static unsigned
GapNow(const struct Sim *s, unsigned now)
{
    unsigned g = now - s->lastDown;
    return s->maxGap > g ? s->maxGap : g;
}

/* A level read as the driver sees it: PKG_LEVEL_*. */
static unsigned
ReadLevel(struct Sim *s, unsigned now)
{
    if ((int)Rand(100) < s->readFailPct) {
        return PKG_LEVEL_UNKNOWN;
    }
    if ((int)Rand(100) < s->zeroBusPct) {
        /* SYS_STS reads 0 (down), PWRON_KEY reads 0: the bus check fails. */
        return PkgLevel(1, 0, 0);
    }
    return PkgLevel(1, !KeyDown(s, now), 1);
}

static void
Isr(struct Sim *s, unsigned now)
{
    int fall = s->latchFall, rise = s->latchRise;
    unsigned level = PKG_LEVEL_UNKNOWN;
    PKG_RESULT r;

    s->isrAt = 0;
    if ((int)Rand(100) < s->readFailPct) {
        /* INT_STS0 unreadable: the line stays low, the ISR comes back in 100 ms. */
        s->isrAt = now + 100;
        return;
    }
    s->latchFall = s->latchRise = 0;
    if (!fall && !rise) {
        return;
    }
    if (PkgNeedsLevel(fall, rise)) {
        level = ReadLevel(s, now + 1);
    }
    s->press.GapMs = GapNow(s, now);
    r = PkgOnEdges(s->state, fall, rise, level, LONG_MS, &s->press);
    Trace(s, fall && rise ? "BOTH" : fall ? "FALL" : "RISE", &r, now, level);
    if (r.Count && Has(&r, PKG_OP_TAP) && KeyDown(s, now + 1) && level == PKG_LEVEL_DOWN) {
        s->tapsWhileDown++;
    }
    Execute(s, &r, now);
    /* A new window: INT_STS0 is empty now. */
    s->maxGap = 0;
    if (level == PKG_LEVEL_DOWN) {
        s->lastDown = now;
    }
}

static void
Timer(struct Sim *s, unsigned now)
{
    PKG_RESULT r;
    unsigned held = now - s->downTime;
    unsigned action = PkgTimerAction(1, s->state, held, LONG_MS);

    s->timerAt = 0;
    if (action == PKG_TIMER_POLL) {
        unsigned level = ReadLevel(s, now);
        if (level == PKG_LEVEL_DOWN) {
            NoteDown(s, now);
        }
        r = PkgOnPoll(1, s->state, held, LONG_MS, level != PKG_LEVEL_UNKNOWN, level == PKG_LEVEL_DOWN,
                      &s->press);
        Trace(s, "poll", &r, now, level);
    } else {
        PKG_HOLD_CHECK c;
        memset(&c, 0, sizeof(c));
        if (action == PKG_TIMER_CHECK) {
            c.ReadOk = (int)Rand(100) >= s->readFailPct;
            if ((int)Rand(100) < s->zeroBusPct) {
                /* Reads "succeed" with zeros: the key looks down, PWRON_KEY reads 0. */
                c.FirstDown = c.SecondDown = 1;
                c.EdgesPending = 0;
                c.BusSane = 0;
            } else {
                c.FirstDown = KeyDown(s, now);
                c.EdgesPending = s->latchFall || s->latchRise;
                c.SecondDown = KeyDown(s, now + 1);
                c.BusSane = 1;
            }
            if (c.ReadOk && c.BusSane && c.FirstDown && c.SecondDown) {
                NoteDown(s, now);
            }
        }
        r = PkgOnTimer(1, s->state, held, LONG_MS, MAX_MS, &c);
        Trace(s, "check", &r, now, c.FirstDown * 10 + c.SecondDown);
    }
    Execute(s, &r, now);
}

static void
Run(struct Sim *s)
{
    unsigned t;
    for (t = 1; t < TICK_END; t++) {
        unsigned i;
        for (i = 0; i < s->presses; i++) {
            if (s->pressAt[i] == t) {
                Edge(s, 1, t);
            }
            if (s->releaseAt[i] == t) {
                Edge(s, 0, t);
            }
        }
        for (i = 0; i < s->glitches; i++) {
            if (s->glitchAt[i] == t) {
                Latch(s, s->glitchKind[i] == 2, t);
            }
        }
        if (s->isrAt == t) {
            Isr(s, t);
        }
        if (s->timerAt == t) {
            Timer(s, t);
        }
    }
}

/* Random presses: taps 30..1900 ms, holds 2000..4500 ms, gaps 100..2500 ms (a human's; under
   PKG_MERGE_GAP_MS a release can be merged, see gesture.h, and the strict rule below would not apply). */
static void
MakePresses(struct Sim *s, int tapsOnly)
{
    unsigned t = 500 + Rand(1000), i;
    s->presses = 2 + Rand(MAX_PRESSES - 1);
    for (i = 0; i < s->presses; i++) {
        unsigned len = (tapsOnly || Rand(3) != 0) ? 30 + Rand(1870) : 2000 + Rand(2500);
        s->pressAt[i] = t;
        s->releaseAt[i] = t + len;
        t += len + 100 + Rand(2400);
    }
}

/*
 * The Vita Pro pattern, inside presses only (the key does not move): a RISE
 * 30..200 ms after the press, then FALL/RISE pairs 0.5..3 s apart, each pair
 * 30..200 ms long; and now and then a glitch pair latched together.
 */
static void
MakeGlitches(struct Sim *s, int pct)
{
    unsigned i;
    s->glitches = 0;
    for (i = 0; i < s->presses && s->glitches + 2 < MAX_GLITCH; i++) {
        unsigned t;
        if ((int)Rand(100) >= pct) {
            continue;
        }
        t = s->pressAt[i] + 30 + Rand(170);
        while (t + 5 < s->releaseAt[i] && s->glitches + 2 < MAX_GLITCH) {
            s->glitchAt[s->glitches] = t;
            s->glitchKind[s->glitches++] = 1;           /* RISE */
            t += 500 + Rand(2500);
            if (t + 5 >= s->releaseAt[i]) {
                break;
            }
            s->glitchAt[s->glitches] = t;
            s->glitchKind[s->glitches++] = 2;           /* FALL */
            t += 30 + Rand(170);
        }
    }
}

/* Every press: exactly one outcome; long ones a hold, short ones a tap. */
static void
Outcomes(const struct Sim *s, unsigned *missed, unsigned *doubles, unsigned *tapHolds, unsigned *extraTaps,
         unsigned *noOutcome)
{
    unsigned i, k;
    for (i = 0; i < s->presses; i++) {
        unsigned len = s->releaseAt[i] - s->pressAt[i];
        unsigned end = i + 1 < s->presses ? s->pressAt[i + 1] : TICK_END;
        unsigned nh = 0, nt = 0;
        for (k = 0; k < s->holds && k < 16; k++) {
            if (s->holdAt[k] >= s->pressAt[i] && s->holdAt[k] < s->releaseAt[i]) {
                nh++;
            }
        }
        for (k = 0; k < s->taps && k < 64; k++) {
            if (s->tapAt[k] >= s->pressAt[i] && s->tapAt[k] < end) {
                nt++;
            }
        }
        if (len >= LONG_MS + 300 && nh == 0) {
            (*missed)++;
        }
        if (nh > 1) {
            (*doubles)++;
        }
        if (len < LONG_MS && nh != 0) {
            (*tapHolds)++;
        }
        if (nt > 1 || (nh != 0 && nt != 0)) {
            (*extraTaps)++;
        }
        if (nh + nt == 0) {
            (*noOutcome)++;
        }
    }
}

static void
Dump(const struct Sim *s)
{
    unsigned i;
    for (i = 0; i < s->presses; i++) {
        printf("  press %u: %u..%u (%u ms)\n", i, s->pressAt[i], s->releaseAt[i], s->releaseAt[i] - s->pressAt[i]);
    }
    for (i = 0; i < s->glitches; i++) {
        printf("  glitch %s at %u\n", s->glitchKind[i] == 1 ? "RISE" : "FALL", s->glitchAt[i]);
    }
}

static void
SimTests(void)
{
    unsigned run, totalHolds = 0, totalTaps = 0, totalGlitches = 0;
    unsigned tapOnlyHolds = 0;
    unsigned scale = getenv("SIMSCALE") ? (unsigned)atoi(getenv("SIMSCALE")) : 1;
    unsigned faultyRuns = 200000 / (scale ? scale : 1), cleanRuns = 50000 / (scale ? scale : 1);

    /* 1. Any faults, glitches or not: never a hold that breaks the rule. */
    for (run = 0; run < faultyRuns; run++) {
        struct Sim s;
        unsigned long long saved = rng;
    replay1:
        memset(&s, 0, sizeof(s));
        s.loseEdgePct = (int)Rand(30);
        s.readFailPct = (int)Rand(30);
        s.zeroBusPct = (int)Rand(10);
        MakePresses(&s, run % 4 == 0);
        MakeGlitches(&s, run % 2 ? 100 : (int)Rand(100));
        totalGlitches += s.glitches;
        Run(&s);
        totalHolds += s.holds;
        totalTaps += s.taps;
        if ((s.holdsBad != 0 || s.tapsWhileDown != 0) && !trace && getenv("TRACE")) {
            trace = 1;
            rng = saved;
            goto replay1;
        }
        if (trace) {
            Dump(&s);
            trace = 0;
        }
        if (s.holdsBad != 0) {
            EXPECT(0, "run %u: %u hold(s) outside a press of %u ms (lose %d%%, fail %d%%, zero %d%%)",
                   run, s.holdsBad, LONG_MS, s.loseEdgePct, s.readFailPct, s.zeroBusPct);
            break;
        }
        if (s.tapsWhileDown != 0) {
            EXPECT(0, "run %u: a tap decided with the key reading down", run);
            break;
        }
        if (run % 4 == 0) {
            tapOnlyHolds += s.holds;
        }
    }
    EXPECT(tapOnlyHolds == 0, "taps only: %u hold(s)", tapOnlyHolds);
    checks++;

    /* 2. Working bus, no lost edges, with and without the device's glitches. */
    for (int glitchy = 0; glitchy < 2; glitchy++) {
        unsigned missed = 0, doubles = 0, tapHolds = 0, extraTaps = 0, none = 0, holds = 0, taps = 0;
        for (run = 0; run < cleanRuns; run++) {
            struct Sim s;
            unsigned long long saved = rng;
            unsigned before = missed + doubles + tapHolds + extraTaps + none;
        replay2:
            memset(&s, 0, sizeof(s));
            MakePresses(&s, 0);
            MakeGlitches(&s, glitchy ? 100 : 0);
            Run(&s);
            if (trace) {
                Dump(&s);
                trace = 0;
                exit(1);
            }
            Outcomes(&s, &missed, &doubles, &tapHolds, &extraTaps, &none);
            if (missed + doubles + tapHolds + extraTaps + none != before && getenv("TRACE2")) {
                printf("run %u: missed %u doubles %u tapHolds %u extra %u none %u\n", run, missed, doubles,
                       tapHolds, extraTaps, none);
                trace = 1;
                rng = saved;
                goto replay2;
            }
            holds += s.holds;
            taps += s.taps;
            if (s.holdsBad != 0) {
                EXPECT(0, "clean run %u (glitches %d): bad hold", run, glitchy);
                break;
            }
        }
        EXPECT(missed == 0, "clean runs (glitches %d): %u real hold(s) missed", glitchy, missed);
        EXPECT(doubles == 0, "clean runs (glitches %d): %u press(es) held twice", glitchy, doubles);
        EXPECT(tapHolds == 0, "clean runs (glitches %d): %u tap(s) taken for a hold", glitchy, tapHolds);
        EXPECT(extraTaps == 0, "clean runs (glitches %d): %u press(es) with more than one outcome", glitchy, extraTaps);
        EXPECT(none == 0, "clean runs (glitches %d): %u press(es) with no outcome", glitchy, none);
        printf("clean runs, glitches %s: %u runs, %u holds, %u taps\n", glitchy ? "in every press" : "off",
               cleanRuns, holds, taps);
    }
    printf("faulty runs: %u (%u holds, %u taps, %u glitch edges)\n", faultyRuns, totalHolds, totalTaps, totalGlitches);
}

/* ------------------------------------------------- the device's recording */

/*
 * December 2, 23:05, 1.0.0.14: "one tap, one slow count-of-five hold, one
 * tap". Reconstructed from pk14-watch.txt (press reports at 47.4, 48.9 and
 * 51.9 s inside the hold, LastHoldMs 93, 187, 62): FALL at the press, RISE
 * ~0.1 s later, FALL/RISE again 1.4 and 4.4 s in, all with the finger down.
 */
static void
DevicePattern(void)
{
    struct Sim s;
    memset(&s, 0, sizeof(s));
    s.presses = 3;
    s.pressAt[0] = 1000;  s.releaseAt[0] = 1080;        /* tap, 80 ms */
    s.pressAt[1] = 2000;  s.releaseAt[1] = 7000;        /* the 5 s hold */
    s.pressAt[2] = 9000;  s.releaseAt[2] = 9110;        /* tap */
    s.glitches = 0;
    s.glitchAt[s.glitches] = 2093; s.glitchKind[s.glitches++] = 1;
    s.glitchAt[s.glitches] = 3400; s.glitchKind[s.glitches++] = 2;
    s.glitchAt[s.glitches] = 3587; s.glitchKind[s.glitches++] = 1;
    s.glitchAt[s.glitches] = 6340; s.glitchKind[s.glitches++] = 2;
    s.glitchAt[s.glitches] = 6402; s.glitchKind[s.glitches++] = 1;
    s.glitchAt[s.glitches] = 6900; s.glitchKind[s.glitches++] = 2;
    Run(&s);
    EXPECT(s.holds == 1, "device pattern: one hold (got %u)", s.holds);
    EXPECT(s.holds >= 1 && s.holdAt[0] >= 4000 && s.holdAt[0] < 4100,
           "device pattern: the hold 2 s into the press (at %u)", s.holds ? s.holdAt[0] : 0);
    EXPECT(s.taps == 2, "device pattern: two taps, the real ones (got %u)", s.taps);
    EXPECT(s.holdsBad == 0, "device pattern: hold inside the press");

    /* The same, both edges of every glitch pair latched in one read. */
    memset(&s, 0, sizeof(s));
    s.presses = 1;
    s.pressAt[0] = 1000; s.releaseAt[0] = 6000;
    for (unsigned t = 1100; t < 5900; t += 700) {
        s.glitchAt[s.glitches] = t;     s.glitchKind[s.glitches++] = 1;
        s.glitchAt[s.glitches] = t + 1; s.glitchKind[s.glitches++] = 2;
    }
    Run(&s);
    EXPECT(s.holds == 1 && s.taps == 0, "merged glitch pairs: one hold, no tap (holds %u, taps %u)", s.holds, s.taps);

    /* A hold with the release edge lost: still one hold, no tap at the end. */
    memset(&s, 0, sizeof(s));
    s.presses = 1;
    s.pressAt[0] = 1000; s.releaseAt[0] = 4000;
    s.loseEdgePct = 0;
    Run(&s);
    EXPECT(s.holds == 1 && s.taps == 0, "plain hold: one hold, no tap");

    /* A tap whose release edge the PMIC never latches: the poll ends it as a tap. */
    memset(&s, 0, sizeof(s));
    s.presses = 1;
    s.pressAt[0] = 1000; s.releaseAt[0] = 1150;
    s.glitchAt[0] = 1100; s.glitchKind[0] = 1;       /* a glitch RISE while down */
    s.glitches = 1;
    s.lastLostEdge = 0;
    s.loseEdgePct = 0;
    Run(&s);
    EXPECT(s.holds == 0 && s.taps == 1, "tap after a glitch: one tap (holds %u, taps %u)", s.holds, s.taps);
}

int
main(void)
{
    TableTests();
    DevicePattern();
    SimTests();
    printf("%d checks, %d failure(s)\n", checks, failures);
    return failures != 0;
}
