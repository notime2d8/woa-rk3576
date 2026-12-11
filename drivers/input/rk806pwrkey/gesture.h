/*
 * gesture.h - the power key's tap / hold decisions, with no WDF in them
 *
 * driver.c feeds these functions what it read from the PMIC and carries out
 * the steps they return, in order. They are plain C so that the host tests
 * (tests/test_gesture.c) can run every case on a PC.
 *
 * The one rule they exist to keep: a hold (a shutdown request) is returned
 * only from PkgOnTimer, only for a press that has lasted LongPressMs, and only
 * when the PMIC has just said twice that the key is down, with no key edge
 * waiting and the bus reading a known register back right. Anything that
 * cannot be read, or reads up, is a tap or nothing.
 *
 * 1.0.0.15: an edge is no longer taken on its own word. On the Vita Pro
 * under 1.0.0.14 every press, even a 5 s hold, ended as a tap about 0.1 s in:
 * the driver saw PWRON_RISE in INT_STS0 while the finger was still down (the
 * firmware's charge screen, polling the same PMIC every 20 ms, saw one
 * PWRON_FALL and SYS_STS PWRON_STS low for the whole hold). Now:
 *   - each key interrupt also reads the key's level (SYS_STS bit 7, with
 *     PWRON_KEY read back as a bus check); a release edge with the key
 *     reading down is a glitch, counted and ignored; a down edge that pairs
 *     with such a glitch does not start the press over;
 *   - while a press is young the timer reads the level every PKG_POLL_MS:
 *     two "up" reads in a row end the press as a tap (a real release whose
 *     edge was lost or rejected); one "up" read restarts the hold clock;
 *   - unreadable or not plausible (bus check failed) is "up": a tap.
 * So a hold now needs LongPressMs of "down" level reads with none "up" in
 * between, besides the checks at expiry that 1.0.0.14 had.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef RK806PWRKEY_GESTURE_H
#define RK806PWRKEY_GESTURE_H

/* Inline, so that a function one user does not call is no warning (MSVC C4505). */
#ifdef _MSC_VER
#define PKG_FN static __inline
#else
#define PKG_FN static inline
#endif

/* Key state with the long press on (LongPressMs != 0). */
#define PK_IDLE                 0
#define PK_DOWN                 1       /* down, timer running, nothing reported yet */
#define PK_LONG_SENT            2       /* still down, the long press has been reported */
#define PK_UNSURE               3       /* down by our count, but the timer gave up reading the key:
                                           a release ends it as a tap */

/* Steps, carried out by the driver in the order given. */
#define PKG_OP_BEGIN_PRESS      1       /* DownTime = now, Presses++, press facts cleared */
#define PKG_OP_TAP              2       /* a short press: report it (PkShortPress) */
#define PKG_OP_LOST_RELEASE     3       /* LostReleases++ (with a TAP after it, or a press restarted) */
#define PKG_OP_START_TIMER      4       /* (re)start the timer, TimerMs */
#define PKG_OP_STOP_TIMER       5
#define PKG_OP_HOLD             6       /* the key has been held LongPressMs: route it (PkgRouteHold) */
#define PKG_OP_RECORD           7       /* counters to Device Parameters */
#define PKG_OP_CHECK_FAILED     8       /* HoldChecksFailed++ */
/* 1.0.0.15 */
#define PKG_OP_GLITCH_RISE      9       /* GlitchRises++, press GlitchRise = 1 */
#define PKG_OP_GLITCH_FALL      10      /* GlitchFalls++, press GlitchRise = 0 */
#define PKG_OP_UP_READ          11      /* press UpReads++ */
#define PKG_OP_RESTART_CLOCK    12      /* DownTime = now, press UpReads = 0, ClockRestarts++ */
#define PKG_OP_LEVEL_RELEASE    13      /* LevelReleases++ (the level said up; a TAP follows) */
#define PKG_OP_POLL_FAILED      14      /* PollFailures++ (diagnostic only) */

#define PKG_MAX_OPS             8

/* SYS_STS PWRON_STS as read in the interrupt (1.0.0.15: on every key edge). */
#define PKG_LEVEL_UNKNOWN       0       /* unreadable, or the bus check failed */
#define PKG_LEVEL_UP            1
#define PKG_LEVEL_DOWN          2

#define PKG_EDGE_RETRY_MS       50      /* an edge is pending at expiry: let the ISR take it first */
#define PKG_CHECK_RETRY_MS      100     /* the key could not be read at expiry: look again */
#define PKG_POLL_MS             30      /* level reads while a press is younger than LongPressMs
                                           (on a 15.6 ms timer tick: every 31-47 ms) */
#define PKG_UP_READS_RELEASE    2       /* this many "up" reads in a row: the key was let go */
#define PKG_MERGE_GAP_MS        75      /* glitch edges are one press only if the key was seen down
                                           (sane reads) at least this often in between */

typedef struct _PKG_RESULT {
    unsigned        NewState;
    unsigned        TimerMs;            /* for PKG_OP_START_TIMER */
    unsigned        Count;
    unsigned char   Op[PKG_MAX_OPS];
} PKG_RESULT;

/* What the driver knows about the press in progress (cleared by BEGIN_PRESS). */
typedef struct _PKG_PRESS {
    int             GlitchRise;         /* a release edge came with the key reading down and no
                                           down edge has come since (for the record only) */
    unsigned        UpReads;            /* "up" level reads in a row from the poll */
    unsigned        GapMs;              /* filled in by the driver before each edge call: the
                                           longest time without a sane "down" read since the
                                           last key interrupt was handled (INT_STS0 was empty
                                           then, so any release since is in this window), up to
                                           now; BEGIN_PRESS counts as a "down" read */
} PKG_PRESS;

/* What the timer read from the PMIC at expiry. */
typedef struct _PKG_HOLD_CHECK {
    int             ReadOk;             /* every I2C read below succeeded */
    int             FirstDown;          /* SYS_STS PWRON_STS low on the first read */
    int             SecondDown;         /* ... and on the second, after INT_STS0 */
    int             EdgesPending;       /* INT_STS0 has PWRON_FALL or PWRON_RISE set */
    int             BusSane;            /* PWRON_KEY read back as at start (or not known then) */
} PKG_HOLD_CHECK;

/* Where a hold goes. */
#define PKG_ROUTE_SERVICE       1       /* a waiting IOCTL: the service shuts Windows down */
#define PKG_ROUTE_SLEEP_BUTTON  2       /* nobody waiting: HID System Sleep, as 1.0.0.13 */

/* What the timer is for, now. */
#define PKG_TIMER_NONE          0
#define PKG_TIMER_POLL          1       /* read the level (PkgOnPoll) */
#define PKG_TIMER_CHECK         2       /* the hold check (PkgOnTimer with a PKG_HOLD_CHECK) */

PKG_FN void
PkgAdd(PKG_RESULT *r, unsigned char op)
{
    if (r->Count < PKG_MAX_OPS) {
        r->Op[r->Count++] = op;
    }
}

PKG_FN void
PkgInit(PKG_RESULT *r, unsigned state)
{
    r->NewState = state;
    r->TimerMs = 0;
    r->Count = 0;
}

/* Does a result do more than keep the timer going (worth a log entry)? */
PKG_FN int
PkgDecides(const PKG_RESULT *r)
{
    unsigned i;

    for (i = 0; i < r->Count; i++) {
        if (r->Op[i] != PKG_OP_START_TIMER && r->Op[i] != PKG_OP_POLL_FAILED) {
            return 1;
        }
    }
    return 0;
}

/* Does PkgOnEdges need the key's level (SYS_STS) for these edges? 1.0.0.15: for any key edge. */
PKG_FN int
PkgNeedsLevel(int fall, int rise)
{
    return fall || rise;
}

/* The level from what the driver read: down only with a sane bus. */
PKG_FN unsigned
PkgLevel(int readOk, int pwronStsSet, int busSane)
{
    if (!readOk || !busSane) {
        return PKG_LEVEL_UNKNOWN;
    }
    return pwronStsSet ? PKG_LEVEL_UP : PKG_LEVEL_DOWN;
}

/*
 * Can a down edge seen now with the key reading down be the pair of a
 * rejected release edge, so that the press goes on? Only if the key has been
 * read down (sane bus) at least every PKG_MERGE_GAP_MS since the last key
 * interrupt was handled, and not up: then it cannot have been let go for
 * longer than that. A release and press again that quick (under 75 ms) is
 * contact bounce, not a second press.
 */
PKG_FN int
PkgSamePress(unsigned state, unsigned level, const PKG_PRESS *press)
{
    return press != NULL && state == PK_DOWN && level == PKG_LEVEL_DOWN && press->UpReads == 0 &&
           press->GapMs <= PKG_MERGE_GAP_MS;
}

PKG_FN void
PkgStartPress(PKG_RESULT *r, unsigned longMs)
{
    PkgAdd(r, PKG_OP_BEGIN_PRESS);
    PkgAdd(r, PKG_OP_START_TIMER);
    r->TimerMs = longMs < PKG_POLL_MS ? longMs : PKG_POLL_MS;
    r->NewState = PK_DOWN;
}

/*
 * Key edges from INT_STS0, LongPressMs != 0. level is PkgLevel's, read in the
 * same interrupt after INT_STS0; press is the driver's.
 */
PKG_FN PKG_RESULT
PkgOnEdges(unsigned state, int fall, int rise, unsigned level, unsigned longMs, const PKG_PRESS *press)
{
    PKG_RESULT r;
    const int down = level == PKG_LEVEL_DOWN;

    PkgInit(&r, state);
    if (!fall && !rise) {
        return r;
    }

    if (state == PK_IDLE) {
        if (fall && rise && !down) {
            /* Down and up again between two looks: a tap. */
            PkgAdd(&r, PKG_OP_BEGIN_PRESS);
            PkgAdd(&r, PKG_OP_TAP);
            PkgAdd(&r, PKG_OP_RECORD);
            PkgAdd(&r, PKG_OP_STOP_TIMER);
            r.NewState = PK_IDLE;
        } else if (fall) {
            /* A press (a quick tap's release edge follows, or the poll sees it up). */
            PkgStartPress(&r, longMs);
            if (rise) {
                /* Both edges, key down: the release in between was a glitch (or bounce). */
                PkgAdd(&r, PKG_OP_GLITCH_RISE);
            }
        }
        /* A release with no press (driver started with the key down): nothing. */
        return r;
    }

    if (state == PK_LONG_SENT) {
        if (down) {
            /* Still held after the hold was sent: edges are glitches; one hold per press. */
            if (rise) {
                PkgAdd(&r, PKG_OP_GLITCH_RISE);
            }
            if (fall) {
                PkgAdd(&r, PKG_OP_GLITCH_FALL);
            }
            PkgAdd(&r, PKG_OP_RECORD);
        } else if (rise || level == PKG_LEVEL_UP) {
            /* Let go after a hold (its release edge here or still to come): nothing to report. */
            PkgAdd(&r, PKG_OP_STOP_TIMER);
            r.NewState = PK_IDLE;
        } else {
            /* A down edge, key unreadable: its release may have been lost; start over. */
            PkgAdd(&r, PKG_OP_LOST_RELEASE);
            PkgStartPress(&r, longMs);
            PkgAdd(&r, PKG_OP_RECORD);
        }
        return r;
    }

    /* PK_DOWN or PK_UNSURE: a press is counted and nothing has been reported. */
    if (rise) {
        if (down) {
            /*
             * The PMIC says released, its level says down. If the key has
             * been watched closely since the last interrupt (PkgSamePress),
             * it was not let go: a glitch. The press, its clock and its
             * timer go on, and a down edge (in this read or later) is its
             * pair. If it has not, it may have been let go and pressed
             * again: start over, as a lost release, and report nothing.
             */
            PkgAdd(&r, PKG_OP_GLITCH_RISE);
            if (!PkgSamePress(state, level, press)) {
                PkgAdd(&r, PKG_OP_LOST_RELEASE);
                PkgStartPress(&r, longMs);
                PkgAdd(&r, PKG_OP_RECORD);
                return r;
            }
            if (fall) {
                PkgAdd(&r, PKG_OP_GLITCH_FALL);
            }
            PkgAdd(&r, PKG_OP_RECORD);
            return r;
        }
        /* Released (or cannot tell: then a tap too). */
        PkgAdd(&r, PKG_OP_TAP);
        PkgAdd(&r, PKG_OP_RECORD);
        PkgAdd(&r, PKG_OP_STOP_TIMER);
        r.NewState = PK_IDLE;
        return r;
    }

    /*
     * A down edge alone, key down, and watched closely since the last
     * interrupt: the pair of a release edge already rejected, or a release
     * shorter than PKG_MERGE_GAP_MS whose edge was lost. Same press.
     */
    if (PkgSamePress(state, level, press)) {
        PkgAdd(&r, PKG_OP_GLITCH_FALL);
        PkgAdd(&r, PKG_OP_RECORD);
        return r;
    }
    /*
     * As 1.0.0.14: a second down edge, not watched closely, means a release
     * in between may have been lost (the PMIC latches PWRON_FALL only on a
     * falling edge). The press starts over, so a short press can never
     * inherit an earlier press's time; the lost press is not reported.
     */
    PkgAdd(&r, PKG_OP_LOST_RELEASE);
    PkgStartPress(&r, longMs);
    PkgAdd(&r, PKG_OP_RECORD);
    return r;
}

/* What the timer should do now. */
PKG_FN unsigned
PkgTimerAction(int inD0, unsigned state, unsigned heldMs, unsigned longMs)
{
    if (!inD0 || state != PK_DOWN || longMs == 0) {
        return PKG_TIMER_NONE;
    }
    return heldMs >= longMs ? PKG_TIMER_CHECK : PKG_TIMER_POLL;
}

/* 1.0.0.14 name, kept for the tests: is the hold check due? */
PKG_FN int
PkgTimerNeedsCheck(int inD0, unsigned state, unsigned heldMs, unsigned longMs)
{
    return PkgTimerAction(inD0, state, heldMs, longMs) == PKG_TIMER_CHECK;
}

PKG_FN unsigned
PkgNextPoll(unsigned heldMs, unsigned longMs)
{
    unsigned left = heldMs < longMs ? longMs - heldMs : 1;
    return left < PKG_POLL_MS ? left : PKG_POLL_MS;
}

/*
 * A level read while the press is younger than LongPressMs (PKG_TIMER_POLL).
 * readOk: SYS_STS and PWRON_KEY were read and PWRON_KEY read back as at
 * start; down: SYS_STS PWRON_STS was low. "Down" never decides a hold by
 * itself (the check at expiry does); "up" can only end the press as a tap.
 */
PKG_FN PKG_RESULT
PkgOnPoll(int inD0, unsigned state, unsigned heldMs, unsigned longMs, int readOk, int down,
          const PKG_PRESS *press)
{
    PKG_RESULT r;
    unsigned upReads = press != NULL ? press->UpReads : 0;

    PkgInit(&r, state);
    if (PkgTimerAction(inD0, state, heldMs, longMs) != PKG_TIMER_POLL) {
        return r;
    }
    if (!readOk) {
        PkgAdd(&r, PKG_OP_POLL_FAILED);
        PkgAdd(&r, PKG_OP_START_TIMER);
        r.TimerMs = PkgNextPoll(heldMs, longMs);
        return r;
    }
    if (down) {
        if (upReads != 0) {
            /* Up for a moment, down again: the hold is counted from now. */
            PkgAdd(&r, PKG_OP_RESTART_CLOCK);
            PkgAdd(&r, PKG_OP_RECORD);
            heldMs = 0;
        }
        PkgAdd(&r, PKG_OP_START_TIMER);
        r.TimerMs = PkgNextPoll(heldMs, longMs);
        return r;
    }
    if (upReads + 1 >= PKG_UP_READS_RELEASE) {
        /* Up, and up again: let go, its release edge lost or rejected. A tap. */
        PkgAdd(&r, PKG_OP_LEVEL_RELEASE);
        PkgAdd(&r, PKG_OP_TAP);
        PkgAdd(&r, PKG_OP_RECORD);
        r.NewState = PK_IDLE;
        return r;
    }
    PkgAdd(&r, PKG_OP_UP_READ);
    PkgAdd(&r, PKG_OP_START_TIMER);
    r.TimerMs = PKG_POLL_MS;
    return r;
}

/*
 * The hold check, LongPressMs after the press (or a re-armed check). inD0
 * and state as the driver has them; Check is only looked at when the press
 * is old enough (the driver reads the PMIC only if PkgTimerAction says
 * PKG_TIMER_CHECK).
 */
PKG_FN PKG_RESULT
PkgOnTimer(int inD0, unsigned state, unsigned heldMs, unsigned longMs, unsigned maxMs,
           const PKG_HOLD_CHECK *check)
{
    PKG_RESULT r;

    PkgInit(&r, state);
    if (!inD0 || state != PK_DOWN || longMs == 0) {
        return r;
    }
    if (heldMs < longMs) {
        /* A callback for a previous press can still be queued. */
        PkgAdd(&r, PKG_OP_START_TIMER);
        r.TimerMs = PkgNextPoll(heldMs, longMs);
        return r;
    }
    if (!check->ReadOk || !check->BusSane) {
        /*
         * Cannot say: no shutdown now. Look again shortly while the press is
         * young enough (a passing I2C error should not cost a real hold);
         * then give up. A release that comes still ends it as a tap.
         */
        PkgAdd(&r, PKG_OP_CHECK_FAILED);
        PkgAdd(&r, PKG_OP_RECORD);
        if (heldMs < maxMs) {
            PkgAdd(&r, PKG_OP_START_TIMER);
            r.TimerMs = PKG_CHECK_RETRY_MS;
        } else {
            r.NewState = PK_UNSURE;
        }
        return r;
    }
    if (check->EdgesPending) {
        /* Let the passive ISR consume the edge before reconsidering a hold. */
        if (heldMs < maxMs) {
            PkgAdd(&r, PKG_OP_START_TIMER);
            r.TimerMs = PKG_EDGE_RETRY_MS;
        } else {
            r.NewState = PK_UNSURE;
        }
        return r;
    }
    if (!check->FirstDown || !check->SecondDown) {
        /* The key is up and its release never came: a tap. */
        PkgAdd(&r, PKG_OP_LOST_RELEASE);
        PkgAdd(&r, PKG_OP_TAP);
        PkgAdd(&r, PKG_OP_RECORD);
        r.NewState = PK_IDLE;
        return r;
    }
    PkgAdd(&r, PKG_OP_HOLD);
    PkgAdd(&r, PKG_OP_RECORD);
    r.NewState = PK_LONG_SENT;
    return r;
}

PKG_FN unsigned
PkgRouteHold(unsigned waitingRequests)
{
    return waitingRequests != 0 ? PKG_ROUTE_SERVICE : PKG_ROUTE_SLEEP_BUTTON;
}

#endif /* RK806PWRKEY_GESTURE_H */
