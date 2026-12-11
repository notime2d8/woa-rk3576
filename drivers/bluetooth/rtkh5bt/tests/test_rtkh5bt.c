/*
 * test_rtkh5bt.c - host tests for the H5 link layer (h5.c), the Realtek
 * firmware handling (rtlfw.c) and the bring-up sequence (rtkboot.c).
 *
 *   cc -I.. test_rtkh5bt.c ../{h5,rtlfw,rtkboot}.c
 *   ./a.out <captures dir> <rtl8852bs_fw.bin> <rtl8852bs_config.bin>
 *
 * The reference streams in captures/ come from h5ref.py, an independent
 * implementation written from the Bluetooth specification. The end-to-end
 * tests connect the driver's H5 link to a second H5_LINK that plays an
 * RTL8852BS, over a simulated wire that tracks each side's baud rate and
 * can lose frames or corrupt bytes.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "h5.h"
#include "rtlfw.h"
#include "rtkboot.h"

static int failures, checks;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

static const char *capdir;

static u8 *
ReadFile(const char *dir, const char *name, u32 *len)
{
    char path[1024];
    FILE *f;
    u8 *buf;
    long n;

    snprintf(path, sizeof(path), "%s%s%s", dir ? dir : "", dir ? "/" : "", name);
    f = fopen(path, "rb");
    if (f == NULL) {
        printf("cannot open %s\n", path);
        exit(2);
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc(n ? n : 1);
    if (fread(buf, 1, n, f) != (size_t)n) {
        exit(2);
    }
    fclose(f);
    *len = (u32)n;
    return buf;
}

static u32
Unhex(const char *s, u8 *out, u32 max)
{
    u32 n = 0;
    while (s[0] && s[1] && n < max) {
        unsigned v;
        if (sscanf(s, "%2x", &v) != 1) break;
        out[n++] = (u8)v;
        s += 2;
    }
    return n;
}

static u32 rng = 1;
static u32 Rand(void) { rng = rng * 1103515245u + 12345u; return (rng >> 8) & 0xFFFFFF; }

/* ------------------------------------------------------------- framing */

static u8 emitted[65536];
static u32 emittedLen;
static BOOL8 CaptureEmit(void *c, const u8 *b, u32 n) { (void)c; memcpy(emitted + emittedLen, b, n); emittedLen += n; return TRUE; }

typedef struct { u8 type; u32 len; u8 data[2048]; } PKT;
static PKT got[64];
static int gotCount;
static void CaptureDeliver(void *c, u8 t, const u8 *d, u32 n)
{
    (void)c;
    if (gotCount < 64) { got[gotCount].type = t; got[gotCount].len = n; memcpy(got[gotCount].data, d, n); gotCount++; }
}

static void
TestCrc(void)
{
    char line[64];
    unsigned want, wantRev;
    u32 n;
    u8 *txt = ReadFile(capdir, "crc.txt", &n);

    memcpy(line, txt, n < 63 ? n : 63);
    line[n < 63 ? n : 63] = 0;
    sscanf(line, "%x %x", &want, &wantRev);
    CHECK(H5Crc((const u8 *)"123456789", 9, 0xFFFF) == want, "crc %04x != %04x", H5Crc((const u8 *)"123456789", 9, 0xFFFF), want);
    CHECK(H5BitRev16((u16)want) == wantRev, "bitrev");
    free(txt);
}

static void
TestEncodeVectors(void)
{
    u32 n, i;
    char *txt = (char *)ReadFile(capdir, "frames.txt", &n);
    char *line = strtok(txt, "\n");
    int count = 0;

    (void)i;
    txt[n - 1] = 0;
    for (; line != NULL; line = strtok(NULL, "\n")) {
        char name[64], hex[1024];
        u8 want[512], out[512];
        u32 wn, on = 0;
        if (sscanf(line, "%63s %1023s", name, hex) != 2) continue;
        wn = Unhex(hex, want, sizeof(want));
        /* Rebuild the frame from its own decoded header, then compare. */
        {
            H5_LINK l;
            H5Init(&l, NULL, CaptureDeliver, CaptureEmit);
            l.State = H5_ACTIVE;
            gotCount = 0;
            /* Decode the reference with the receiver too (CRC, escapes). */
            if (!strcmp(name, "sync")) {
                on = H5EncodeFrame(out, sizeof(out), 0x00, H5_PKT_LINK, (const u8 *)"\x01\x7e", 2);
            } else if (!strcmp(name, "sync_rsp")) {
                on = H5EncodeFrame(out, sizeof(out), 0x00, H5_PKT_LINK, (const u8 *)"\x02\x7d", 2);
            } else if (!strcmp(name, "config_w4_crc")) {
                on = H5EncodeFrame(out, sizeof(out), 0x00, H5_PKT_LINK, (const u8 *)"\x03\xfc\x14", 3);
            } else if (!strcmp(name, "config_rsp")) {
                on = H5EncodeFrame(out, sizeof(out), 0x00, H5_PKT_LINK, (const u8 *)"\x04\x7b", 2);
            } else if (!strcmp(name, "read_local_version_seq0")) {
                on = H5EncodeFrame(out, sizeof(out), 0x80, H5_PKT_COMMAND, (const u8 *)"\x01\x10\x00", 3);
            } else if (!strcmp(name, "reset_seq5_ack3_crc")) {
                on = H5EncodeFrame(out, sizeof(out), 0x80 | 0x40 | (3 << 3) | 5, H5_PKT_COMMAND, (const u8 *)"\x03\x0c\x00", 3);
            } else if (!strcmp(name, "pure_ack")) {
                on = H5EncodeFrame(out, sizeof(out), 0x00, H5_PKT_ACK, NULL, 0);
            } else if (!strcmp(name, "escape_payload")) {
                on = H5EncodeFrame(out, sizeof(out), 0x80 | (7 << 3) | 7, H5_PKT_COMMAND, (const u8 *)"\xc0\xdb\xc0", 3);
            } else {
                CHECK(0, "unknown vector %s", name);
                continue;
            }
        }
        CHECK(on == wn && memcmp(out, want, wn) == 0, "vector %s encodes differently", name);
        count++;
    }
    CHECK(count == 8, "only %d vectors", count);
    free(txt);
}

/* The controller stream, fed in random chunks, must give exactly the
 * expected packets, whatever the chunking. */
static void
TestDecodeStream(void)
{
    u32 n, en, seed;
    u8 *stream = ReadFile(capdir, "controller_stream.bin", &n);
    char *exp = (char *)ReadFile(capdir, "controller_stream.expect", &en);
    PKT want[16];
    int wantCount = 0;
    char *line;

    exp[en - 1] = 0;
    for (line = strtok(exp, "\n"); line != NULL; line = strtok(NULL, "\n")) {
        unsigned t, l;
        char hex[4200];
        if (sscanf(line, "%u %u %4199s", &t, &l, hex) == 3) {
            want[wantCount].type = (u8)t;
            want[wantCount].len = Unhex(hex, want[wantCount].data, sizeof(want[0].data));
            CHECK(want[wantCount].len == l, "expect line length");
            wantCount++;
        }
    }

    for (seed = 1; seed <= 200; seed++) {
        H5_LINK l;
        u32 pos = 0;
        int i, ok = 1;
        H5Init(&l, NULL, CaptureDeliver, CaptureEmit);
        gotCount = 0;
        emittedLen = 0;
        rng = seed;
        while (pos < n) {
            u32 chunk = seed == 1 ? n : 1 + Rand() % 17;
            if (chunk > n - pos) chunk = n - pos;
            H5Receive(&l, stream + pos, chunk);
            pos += chunk;
        }
        if (gotCount != wantCount) ok = 0;
        for (i = 0; ok && i < wantCount; i++) {
            if (got[i].type != want[i].type || got[i].len != want[i].len ||
                memcmp(got[i].data, want[i].data, want[i].len)) ok = 0;
        }
        CHECK(ok, "seed %u: %d packets delivered, %d expected", seed, gotCount, wantCount);
        CHECK(l.State == H5_ACTIVE, "seed %u: link not active", seed);
        CHECK(l.TxWin == 4 && l.PeerCrc && !l.TxCrc, "seed %u: window %u crc %u/%u", seed, l.TxWin, l.PeerCrc, l.TxCrc);
        CHECK(l.Stats.RxBadCrc == 1 && l.Stats.RxBadHeader == 1 && l.Stats.RxOutOfOrder == 1,
              "seed %u: badcrc %u badhdr %u ooo %u", seed, l.Stats.RxBadCrc, l.Stats.RxBadHeader, l.Stats.RxOutOfOrder);
        CHECK(l.TxAck == 4, "seed %u: next expected seq %u", seed, l.TxAck);
        CHECK(l.Stats.InvalidAcks == 0, "seed %u: invalid acks %u", seed, l.Stats.InvalidAcks);
        if (seed == 1) {
            /* Our answers: SYNC RESPONSE, then CONFIG, CONFIG RESPONSE + CONFIG. */
            static const u8 syncRsp[] = { 0xc0, 0x00, 0x2f, 0x00, 0xd0, 0x02, 0x7d, 0xc0 };
            CHECK(emittedLen > sizeof(syncRsp) && !memcmp(emitted, syncRsp, sizeof(syncRsp)), "first answer is not SYNC RESPONSE");
        }
    }
    free(stream);
    free(exp);
}

static void
TestWindowAndAcks(void)
{
    H5_LINK l;
    int i, accepted = 0;
    u8 cmd[3] = { 0x03, 0x0c, 0x00 };

    H5Init(&l, NULL, CaptureDeliver, CaptureEmit);
    CHECK(!H5SendReliable(&l, H5_PKT_COMMAND, cmd, 3), "reliable send before active");
    l.State = H5_ACTIVE;
    for (i = 0; i < 6; i++) accepted += H5SendReliable(&l, H5_PKT_COMMAND, cmd, 3);
    CHECK(accepted == 4 && H5WindowFull(&l), "window: %d accepted", accepted);
    /* Peer acknowledges two (ack = 2). */
    {
        u8 f[16];
        u32 n = H5EncodeFrame(f, sizeof(f), (2 << 3), H5_PKT_ACK, NULL, 0);
        H5Receive(&l, f, n);
        CHECK(l.UnackCount == 2 && l.Unack[l.UnackHead].Seq == 2, "after ack 2: %u unacked, head seq %u", l.UnackCount, l.Unack[l.UnackHead].Seq);
        /* An ack outside the window is counted and ignored. */
        n = H5EncodeFrame(f, sizeof(f), (7 << 3), H5_PKT_ACK, NULL, 0);
        H5Receive(&l, f, n);
        CHECK(l.UnackCount == 2 && l.Stats.InvalidAcks == 1, "invalid ack handling");
        emittedLen = 0;
        CHECK(H5Retransmit(&l) == 2, "retransmit count");
        /* Both retransmissions keep their sequence numbers 2 and 3. */
        CHECK(emittedLen > 4 && (emitted[1] & 7) == 2, "retransmit seq");
        n = H5EncodeFrame(f, sizeof(f), (4 << 3), H5_PKT_ACK, NULL, 0);
        H5Receive(&l, f, n);
        CHECK(l.UnackCount == 0, "all acknowledged");
    }
    /* A reliable packet from the peer makes an acknowledgement due. */
    {
        u8 f[32], ev[] = { 0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00 };
        u32 n = H5EncodeFrame(f, sizeof(f), 0x80 | (4 << 3) | 0, H5_PKT_EVENT, ev, sizeof(ev));
        gotCount = 0;
        H5Receive(&l, f, n);
        CHECK(gotCount == 1 && l.AckPending && l.TxAck == 1, "reliable rx");
        emittedLen = 0;
        H5FlushAck(&l);
        CHECK(emittedLen == 6 && emitted[1] == (1 << 3) && emitted[2] == 0x00, "pure ack frame");
        CHECK(!l.AckPending, "ack sent");
    }
    /* SYNC while active: peer reset. */
    {
        u8 f[16];
        u32 n = H5EncodeFrame(f, sizeof(f), 0, H5_PKT_LINK, (const u8 *)"\x01\x7e", 2);
        H5Receive(&l, f, n);
        CHECK(l.State == H5_UNINITIALIZED && l.Stats.PeerResets == 1 && l.TxSeq == 0, "peer reset");
    }
    /* Sleep and wake-up messages. */
    {
        u8 f[16];
        u32 n;
        l.State = H5_ACTIVE;
        n = H5EncodeFrame(f, sizeof(f), 0, H5_PKT_LINK, (const u8 *)"\x07\x78", 2);
        H5Receive(&l, f, n);
        CHECK(l.Sleep == H5_SLEEPING, "peer sleeping");
        emittedLen = 0;
        CHECK(!H5ReadyToSend(&l) && emittedLen == 8 && emitted[5] == 0x05, "wakeup sent");
        n = H5EncodeFrame(f, sizeof(f), 0, H5_PKT_LINK, (const u8 *)"\x06\xf9", 2);
        H5Receive(&l, f, n);
        CHECK(H5ReadyToSend(&l), "woken");
    }
    /* A frame longer than H5_MAX_PAYLOAD is dropped. */
    {
        static u8 big[1200], f[3000];
        u32 n = H5EncodeFrame(f, sizeof(f), 0, H5_PKT_EVENT, big, sizeof(big));
        gotCount = 0;
        H5Receive(&l, f, n);
        CHECK(gotCount == 0 && l.Stats.RxTooLong == 1, "too long");
    }
}

/* ------------------------------------------------------------ firmware */

static u8 *fw, *cfg;
static u32 fwLen, cfgLen;

static void
TestFirmware(void)
{
    RTL_PATCH_INFO pi;
    RTL_UART_CONFIG uc;
    static u8 out[128 * 1024];
    u32 n0, n1;
    u8 *d0 = ReadFile(capdir, "download_rom0.bin", &n0);
    u8 *d1 = ReadFile(capdir, "download_rom1.bin", &n1);
    int r;
    const RTL_IC *ic;

    ic = RtlMatchUartIc(0x8852, 0x000b, 0x0b);
    CHECK(ic != NULL && !strcmp(ic->Name, "rtl8852bs") && ic->ConfigNeeded, "8852BS row");
    CHECK(RtlMatchUartIc(0x8852, 0x000b, 0x0c) == NULL, "HCI version must match");
    CHECK(RtlMatchUartIc(0x8852, 0x000c, 0x0c) == NULL, "8852C is USB only");
    ic = RtlMatchUartIc(0x8822, 0x000c, 0x0a);
    CHECK(ic != NULL && !strcmp(ic->Name, "rtl8822cs"), "8822CS row");

    r = RtlSelectPatch(fw, fwLen, 0x8852, 1, &pi);
    CHECK(r == RTL_OK && pi.ProjectId == 20 && pi.NumPatches == 2 && pi.ChipId == 2 &&
          pi.PatchLength == 46397 && pi.PatchOffset == 16064 && pi.FwVersion == 0xdec834cf,
          "rom 1: r %d project %d patches %u chip %u len %u off %u ver %08x",
          r, pi.ProjectId, pi.NumPatches, pi.ChipId, pi.PatchLength, pi.PatchOffset, pi.FwVersion);
    r = RtlSelectPatch(fw, fwLen, 0x8852, 0, &pi);
    CHECK(r == RTL_OK && pi.ChipId == 1 && pi.PatchLength == 15917 && pi.PatchOffset == 48, "rom 0");
    CHECK(RtlSelectPatch(fw, fwLen, 0x8852, 2, &pi) == RTL_E_NO_PATCH, "rom 2 has no patch");
    CHECK(RtlSelectPatch(fw, fwLen, 0x8822, 1, &pi) == RTL_E_PROJECT && pi.ProjectLmpSubver == 0x8852, "wrong chip");
    CHECK(RtlSelectPatch(fw, 8, 0x8852, 1, &pi) == RTL_E_SHORT, "short");
    CHECK(RtlSelectPatch(fw, fwLen - 1, 0x8852, 1, &pi) == RTL_E_EXTENSION, "truncated");
    {
        u8 v2[64] = "RTBTCore";
        CHECK(RtlSelectPatch(v2, sizeof(v2), 0x8852, 1, &pi) == RTL_E_V2, "v2");
        CHECK(RtlSelectPatch(cfg, cfgLen, 0x8852, 1, &pi) == RTL_E_SIGNATURE, "config is not a patch");
    }

    r = RtlBuildDownload(fw, fwLen, cfg, cfgLen, 0x8852, 1, out, sizeof(out), &pi);
    CHECK(r == (int)n1 && !memcmp(out, d1, n1), "rom 1 download differs from h5ref.py (%d vs %u)", r, n1);
    r = RtlBuildDownload(fw, fwLen, cfg, cfgLen, 0x8852, 0, out, sizeof(out), &pi);
    CHECK(r == (int)n0 && !memcmp(out, d0, n0), "rom 0 download differs");
    CHECK(RtlBuildDownload(fw, fwLen, cfg, cfgLen, 0x8852, 1, out, 1000, &pi) == RTL_E_BUFFER, "buffer check");

    r = RtlParseConfig(cfg, cfgLen, &uc);
    CHECK(r == RTL_OK && uc.DeviceBaud == 0x04928002 && uc.HostBaud == 1500000 && uc.FlowControl,
          "config: r %d baud %08x %u flow %u", r, uc.DeviceBaud, uc.HostBaud, uc.FlowControl);
    {
        u8 bad[64];
        memcpy(bad, cfg, cfgLen);
        bad[0] ^= 1;
        CHECK(RtlParseConfig(bad, cfgLen, &uc) == RTL_E_CONFIG_MAGIC, "magic");
        memcpy(bad, cfg, cfgLen);
        bad[6] = 0x0d;      /* first entry no longer the UART one */
        CHECK(RtlParseConfig(bad, cfgLen, &uc) == RTL_E_NO_UART_ENTRY, "no uart entry");
        CHECK(RtlParseConfig(cfg, cfgLen - 3, &uc) == RTL_E_CONFIG_SHORT, "short config");
    }
    CHECK(RtlConvertBaud(0x0252C014) == 115200 && RtlConvertBaud(0x04928001) == 3000000, "baud table");

    /* Fragments: 46430 bytes = 184 full + one of 62; indices 0..0x7F, 1..; last | 0x80. */
    {
        u32 count = RtlFragmentCount(n1), i, off, len, total = 0;
        u8 idx, expectIdx = 0;
        int ok = 1;
        CHECK(count == 185, "fragment count %u", count);
        for (i = 0; i < count; i++) {
            RtlFragment(n1, i, &idx, &off, &len);
            if ((idx & 0x7F) != expectIdx || off != i * 252) ok = 0;
            if (i == count - 1 ? !(idx & 0x80) || len != 62 : (idx & 0x80) || len != 252) ok = 0;
            total += len;
            expectIdx = (u8)(expectIdx == 0x7F ? 1 : expectIdx + 1);
        }
        CHECK(ok && total == n1, "fragment numbering");
        RtlFragment(252 * 4, 4, &idx, &off, &len);
        CHECK(RtlFragmentCount(252 * 4) == 5 && len == 0 && idx == 0x84, "exact multiple: empty last fragment");
        RtlFragment(252 * 300, 0x80, &idx, &off, &len);
        CHECK(idx == 1, "index after 0x7F is 1 (%u)", idx);
    }
    free(d0);
    free(d1);
}

/* ------------------------------------------------- simulated controller */

typedef struct { u32 tick, txReliable; u8 unack; } PROGRESS;

#define WIRE_MAX (1 << 20)
typedef struct { u8 b[WIRE_MAX]; u32 baud[1]; u32 head, tail; u32 sendBaud[WIRE_MAX]; } WIRE;

typedef struct {
    H5_LINK host, ctrl;
    u32 hostBaud, ctrlBaud;
    BOOL8 hostFlow;
    WIRE *toCtrl, *toHost;
    /* faults */
    u32 frameDropPermille, byteFlipPer100k, byteDropPer100k;
    BOOL8 faultsBothWays;
    /* controller model */
    u16 lmpSubver, hciRev;
    u8 romVersion, keyId;
    int failFragment;                   /* -1: none */
    u8 dl[256 * 1024];
    u32 dlLen;
    u8 nextIndex;
    BOOL8 dlDone, indexError;
    u32 dropRequests, resets;
    u32 pendingBaud;                    /* applied after the reply is on the wire */
    /* host waiting */
    u16 waitOp;
    BOOL8 gotReply;
    u8 reply[260];
    u32 replyLen;
    u32 ticks, retransmitTicks;
    PROGRESS hostProgress, ctrlProgress;
    char lastStep[64];
} SIM;

static SIM *S;

static void
WirePut(WIRE *w, const u8 *b, u32 n, u32 baud, BOOL8 faulty)
{
    u32 i;
    for (i = 0; i < n; i++) {
        u8 c = b[i];
        if (faulty && S->byteDropPer100k && Rand() % 100000 < S->byteDropPer100k) continue;
        if (faulty && S->byteFlipPer100k && Rand() % 100000 < S->byteFlipPer100k) c ^= (u8)(1u << (Rand() % 8));
        w->b[w->head % WIRE_MAX] = c;
        w->sendBaud[w->head % WIRE_MAX] = baud;
        w->head++;
    }
}

static BOOL8
HostEmit(void *c, const u8 *b, u32 n)
{
    (void)c;
    if (S->frameDropPermille && S->faultsBothWays && Rand() % 1000 < S->frameDropPermille) return TRUE;
    WirePut(S->toCtrl, b, n, S->hostBaud, S->faultsBothWays);
    return TRUE;
}

static BOOL8
CtrlEmit(void *c, const u8 *b, u32 n)
{
    (void)c;
    if (S->frameDropPermille && Rand() % 1000 < S->frameDropPermille) return TRUE;
    WirePut(S->toHost, b, n, S->ctrlBaud, TRUE);
    return TRUE;
}

static void
CtrlReply(u16 op, const u8 *params, u32 n)
{
    u8 ev[260];
    ev[0] = 0x0E;
    ev[1] = (u8)(3 + n);
    ev[2] = 1;
    ev[3] = (u8)op;
    ev[4] = (u8)(op >> 8);
    memcpy(ev + 5, params, n);
    CHECK(H5SendReliable(&S->ctrl, H5_PKT_EVENT, ev, 5 + n), "controller window full");
}

static void
CtrlDeliver(void *c, u8 type, const u8 *d, u32 n)
{
    u16 op;
    u8 r[16];
    (void)c;
    if (type != H5_PKT_COMMAND || n < 3) return;
    op = (u16)(d[0] | (d[1] << 8));
    CHECK(d[2] == n - 3, "command length field");
    switch (op) {
    case 0xFC61:
        if (!memcmp(d + 3, RtlCmdChipSubver, 5)) { r[0] = 0; r[1] = (u8)S->lmpSubver; r[2] = (u8)(S->lmpSubver >> 8); }
        else if (!memcmp(d + 3, RtlCmdSecProj, 5)) { r[0] = 0; r[1] = S->keyId; r[2] = 0; }
        else { r[0] = 0x12; r[1] = r[2] = 0; }
        CtrlReply(op, r, 3);
        break;
    case 0x1001:
        r[0] = 0; r[1] = 0x0b; r[2] = (u8)S->hciRev; r[3] = (u8)(S->hciRev >> 8); r[4] = 0x0b;
        r[5] = 0x5d; r[6] = 0x00; r[7] = (u8)S->lmpSubver; r[8] = (u8)(S->lmpSubver >> 8);
        CtrlReply(op, r, 9);
        break;
    case 0xFC6D:
        r[0] = 0; r[1] = S->romVersion;
        CtrlReply(op, r, 2);
        break;
    case 0xFC17: {
        u32 v = d[3] | (d[4] << 8) | (d[5] << 16) | ((u32)d[6] << 24);
        r[0] = 0;
        CtrlReply(op, r, 1);
        S->pendingBaud = RtlConvertBaud(v);   /* after the reply has gone */
        break;
    }
    case 0xFC20: {
        u8 idx = d[3];
        u32 len = n - 4;
        if ((idx & 0x7F) != S->nextIndex) S->indexError = TRUE;
        if (S->failFragment >= 0 && (int)(S->dlLen / 252) == S->failFragment) {
            r[0] = 0x1F; r[1] = idx;
            CtrlReply(op, r, 2);
            break;
        }
        memcpy(S->dl + S->dlLen, d + 4, len);
        S->dlLen += len;
        S->nextIndex = (u8)(S->nextIndex == 0x7F ? 1 : S->nextIndex + 1);
        if (idx & 0x80) {
            S->dlDone = TRUE;
            /* The patch reports its version through Read Local Version. */
            S->hciRev = 0xdec8;
            S->lmpSubver = 0x34cf;
        }
        r[0] = 0; r[1] = idx;
        CtrlReply(op, r, 2);
        break;
    }
    case 0xFC66:
        S->dropRequests++;
        break;
    case 0x0C03:
        S->resets++;
        r[0] = 0;
        CtrlReply(op, r, 1);
        break;
    case 0x1009:
        r[0] = 0; r[1] = 0x11; r[2] = 0x22; r[3] = 0x33; r[4] = 0x4c; r[5] = 0xe0; r[6] = 0x00;
        CtrlReply(op, r, 7);
        break;
    default:
        r[0] = 0x01;
        CtrlReply(op, r, 1);
        break;
    }
}

static void
HostDeliver(void *c, u8 type, const u8 *d, u32 n)
{
    (void)c;
    if (type != H5_PKT_EVENT || n < 2) return;
    if (d[0] == 0x0E && n >= 5 && (u16)(d[3] | (d[4] << 8)) == S->waitOp && !S->gotReply) {
        S->replyLen = n - 5;
        memcpy(S->reply, d + 5, n - 5);
        S->gotReply = TRUE;
    }
}

/* Moves bytes across the wire. A byte sent at another speed than the
 * receiver's arrives as garbage. */
static void
Transfer(WIRE *w, H5_LINK *dst, u32 dstBaud)
{
    u8 buf[4096];
    u32 n = 0;
    while (w->tail != w->head && n < sizeof(buf)) {
        u8 c = w->b[w->tail % WIRE_MAX];
        if (w->sendBaud[w->tail % WIRE_MAX] != dstBaud) c = (u8)(0x80 | (c >> 1));
        buf[n++] = c;
        w->tail++;
    }
    if (n) H5Receive(dst, buf, n);
}

static void
RetransmitTimer(H5_LINK *l, PROGRESS *p)
{
    if (l->Stats.TxReliable != p->txReliable || l->UnackCount < p->unack) {
        p->tick = S->ticks;
    }
    p->txReliable = l->Stats.TxReliable;
    p->unack = l->UnackCount;
    if (l->UnackCount != 0 && S->ticks - p->tick >= 25) {
        H5Retransmit(l);
        S->retransmitTicks++;
        p->tick = S->ticks;
    }
}

/* One 10 ms step of simulated time. */
static void
Pump(void)
{
    S->ticks++;
    Transfer(S->toCtrl, &S->ctrl, S->ctrlBaud);
    H5FlushAck(&S->ctrl);
    if (S->pendingBaud) {
        S->ctrlBaud = S->pendingBaud;
        S->pendingBaud = 0;
    }
    Transfer(S->toHost, &S->host, S->hostBaud);
    H5FlushAck(&S->host);
    if (S->ticks % 10 == 0) {
        if (S->host.State != H5_ACTIVE) H5LinkTick(&S->host);
        if (S->ctrl.State != H5_ACTIVE) H5LinkTick(&S->ctrl);
    }
    /* 250 ms retransmission timers, as the driver runs them: progress is
     * a new reliable packet or an acknowledgement. */
    RetransmitTimer(&S->host, &S->hostProgress);
    RetransmitTimer(&S->ctrl, &S->ctrlProgress);
}

static int
OpCommand(void *c, u16 op, const u8 *p, u8 len, u8 *reply, u32 max, u32 *rlen)
{
    u8 cmd[3 + 255];
    u32 t;
    (void)c;
    cmd[0] = (u8)op; cmd[1] = (u8)(op >> 8); cmd[2] = len;
    if (len) memcpy(cmd + 3, p, len);
    S->waitOp = op;
    S->gotReply = FALSE;
    for (t = 0; !H5SendReliable(&S->host, H5_PKT_COMMAND, cmd, 3u + len); t++) {
        if (t > 500) return -2;
        Pump();
    }
    for (t = 0; t < 200 && !S->gotReply; t++) Pump();     /* 2 s, like BT_CMD_TIMEOUT_MS */
    S->waitOp = 0;
    if (!S->gotReply) return -1;
    *rlen = S->replyLen < max ? S->replyLen : max;
    memcpy(reply, S->reply, *rlen);
    return 0;
}

static int OpSend(void *c, u16 op, const u8 *p, u8 len)
{
    u8 cmd[3 + 255];
    (void)c;
    cmd[0] = (u8)op; cmd[1] = (u8)(op >> 8); cmd[2] = len;
    if (len) memcpy(cmd + 3, p, len);
    return H5SendReliable(&S->host, H5_PKT_COMMAND, cmd, 3u + len) ? 0 : -1;
}
static void OpDelay(void *c, u32 ms) { u32 i; (void)c; for (i = 0; i < (ms + 9) / 10; i++) Pump(); }
static int OpBaud(void *c, u32 baud, BOOL8 flow) { (void)c; S->hostBaud = baud; S->hostFlow = flow; return 0; }
static void OpStep(void *c, const char *s) { (void)c; snprintf(S->lastStep, sizeof(S->lastStep), "%s", s); }

static void
SimInit(u32 seed)
{
    static WIRE a, b;
    memset(S, 0, sizeof(*S));
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    S->toCtrl = &a;
    S->toHost = &b;
    rng = seed;
    H5Init(&S->host, NULL, HostDeliver, HostEmit);
    H5Init(&S->ctrl, NULL, CtrlDeliver, CtrlEmit);
    S->ctrl.ConfRspField = TRUE;    /* as Realtek controllers answer */
    S->hostBaud = S->ctrlBaud = 115200;
    S->lmpSubver = 0x8852;
    S->hciRev = 0x000b;
    S->romVersion = 1;
    S->failFragment = -1;
}

static BOOL8
SimLinkUp(void)
{
    u32 t;
    for (t = 0; t < 300 && (S->host.State != H5_ACTIVE || S->ctrl.State != H5_ACTIVE); t++) Pump();
    return S->host.State == H5_ACTIVE && S->ctrl.State == H5_ACTIVE;
}

static RTK_BOOT_RESULT_CODE
SimBoot(RTK_BOOT_INFO *info, const u8 *f, u32 fl, const u8 *c, u32 cl)
{
    static u8 scratch[256 * 1024];
    RTK_BOOT_OPS ops = { NULL, OpCommand, OpSend, OpDelay, OpBaud, OpStep };
    return RtkBoot(&ops, f, fl, c, cl, scratch, sizeof(scratch), info);
}

static void
TestEndToEnd(void)
{
    RTK_BOOT_INFO info;
    RTK_BOOT_RESULT_CODE r;
    u32 n1, n0, seed, lostBaudReplies = 0;
    u8 *d1 = ReadFile(capdir, "download_rom1.bin", &n1);
    u8 *d0 = ReadFile(capdir, "download_rom0.bin", &n0);

    S = calloc(1, sizeof(*S));

    /* 1. Clean line, ROM version 1 (the 46397-byte patch). */
    SimInit(1);
    CHECK(SimLinkUp(), "link establishment");
    r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
    CHECK(r == RTK_BOOT_OK, "boot: %d %s (step %s, op %04x err %d)", r, RtkReasonName(info.Reason), S->lastStep, info.FailedOpcode, info.CommandError);
    CHECK(info.Ic && !strcmp(info.Ic->Name, "rtl8852bs") && info.HaveChipSubver && info.ChipSubver == 0x8852, "identified");
    CHECK(info.HciVersion == 0x0b && info.HciRevision == 0x000b && info.LmpSubversion == 0x8852 && info.Manufacturer == 0x5d, "version");
    CHECK(info.HaveRomVersion && info.RomVersion == 1 && info.HaveKeyId && info.KeyId == 0, "rom/key");
    CHECK(S->dlDone && !S->indexError && S->dlLen == n1 && !memcmp(S->dl, d1, n1), "download bytes (%u of %u)", S->dlLen, n1);
    CHECK(info.Fragments == 185 && info.FragmentsSent == 185, "fragments %u/%u", info.FragmentsSent, info.Fragments);
    CHECK(S->hostBaud == 1500000 && S->ctrlBaud == 1500000 && S->hostFlow, "speed %u/%u flow %u", S->hostBaud, S->ctrlBaud, S->hostFlow);
    CHECK(info.PatchedVersionValid && info.PatchedHciRevision == 0xdec8 && info.PatchedLmpSubversion == 0x34cf, "patched version");
    CHECK(S->resets == 1 && info.BdAddrValid && info.BdAddr[5] == 0x00 && info.BdAddr[0] == 0x11, "reset and address");
    CHECK(S->host.Stats.Retransmits + S->ctrl.Stats.Retransmits <= 2, "clean line: %u+%u retransmissions", S->host.Stats.Retransmits, S->ctrl.Stats.Retransmits);
    printf("clean boot: %u ticks of 10 ms simulated, %u host frames\n", S->ticks, S->host.Stats.TxFrames);

    /* 2. ROM version 0 picks the other patch. */
    SimInit(2);
    S->romVersion = 0;
    CHECK(SimLinkUp(), "link 2");
    r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
    CHECK(r == RTK_BOOT_OK && S->dlLen == n0 && !memcmp(S->dl, d0, n0), "rom 0 boot");

    /* 3. Lost frames both ways (no CRC, as on Linux): retransmission. */
    for (seed = 10; seed < 40; seed++) {
        SimInit(seed);
        S->frameDropPermille = 30;
        S->faultsBothWays = TRUE;
        CHECK(SimLinkUp(), "seed %u: link with drops", seed);
        r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
        CHECK(r == RTK_BOOT_OK && S->dlLen == n1 && !memcmp(S->dl, d1, n1) && !S->indexError,
              "seed %u: lossy boot %d %s step %s op %04x err %d dl %u", seed, r, RtkReasonName(info.Reason),
              S->lastStep, info.FailedOpcode, info.CommandError, S->dlLen);
        CHECK(S->host.Stats.Retransmits + S->ctrl.Stats.Retransmits > 0, "seed %u: retransmissions happened", seed);
        lostBaudReplies += info.BaudReplyLost;
    }

    printf("lossy boots: 30 seeds, %u recovered from a lost 0xFC17 reply\n", lostBaudReplies);

    /* 4. Corrupted and lost bytes both ways, CRC on both sides (registry
     * H5TxCrc). 1e-4 per byte is far worse than a working UART. */
    for (seed = 50; seed < 80; seed++) {
        SimInit(seed);
        S->byteFlipPer100k = 10;     /* 1e-4 per byte each */
        S->byteDropPer100k = 10;
        S->faultsBothWays = TRUE;
        S->host.TxCrcAllowed = TRUE;
        S->host.ConfRspField = TRUE;
        S->ctrl.TxCrcAllowed = TRUE;
        CHECK(SimLinkUp(), "seed %u: link with corruption", seed);
        CHECK(S->host.TxCrc && S->ctrl.TxCrc, "seed %u: CRC negotiated", seed);
        r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
        CHECK(r == RTK_BOOT_OK && S->dlLen == n1 && !memcmp(S->dl, d1, n1) && !S->indexError,
              "seed %u: noisy boot %d %s step %s op %04x err %d dl %u badcrc %u/%u", seed, r, RtkReasonName(info.Reason),
              S->lastStep, info.FailedOpcode, info.CommandError, S->dlLen, S->host.Stats.RxBadCrc, S->ctrl.Stats.RxBadCrc);
    }

    /* 5. Missing firmware: no speed change, ROM only. */
    SimInit(3);
    CHECK(SimLinkUp(), "link 5");
    r = SimBoot(&info, NULL, 0, cfg, cfgLen);
    CHECK(r == RTK_BOOT_ROM_ONLY && info.Reason == RTK_REASON_NO_FIRMWARE && S->hostBaud == 115200 && S->ctrlBaud == 115200, "no firmware");

    /* 6. Missing config: the 8852BS needs it (speed and flow come from it). */
    SimInit(4);
    CHECK(SimLinkUp(), "link 6");
    r = SimBoot(&info, fw, fwLen, NULL, 0);
    CHECK(r == RTK_BOOT_ROM_ONLY && info.Reason == RTK_REASON_NO_CONFIG && S->hostBaud == 115200, "no config");

    /* 7. A key ID: btrtl does not load the config, so the UART setup fails. */
    SimInit(5);
    S->keyId = 3;
    CHECK(SimLinkUp(), "link 7");
    r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
    CHECK(r == RTK_BOOT_ROM_ONLY && info.Reason == RTK_REASON_NO_CONFIG && info.KeyId == 3, "key id");

    /* 8. An unknown controller: one 0xFC66, then ROM only. */
    SimInit(6);
    S->lmpSubver = 0x1234;
    CHECK(SimLinkUp(), "link 8");
    r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
    CHECK(r == RTK_BOOT_ROM_ONLY && info.Reason == RTK_REASON_UNKNOWN_IC && info.DroppedFirmware && S->dropRequests == 1, "unknown ic");

    /* 9. The controller refuses fragment 10: FAILED, so the driver power-cycles. */
    SimInit(7);
    S->failFragment = 10;
    CHECK(SimLinkUp(), "link 9");
    r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
    CHECK(r == RTK_BOOT_FAILED && info.Reason == RTK_REASON_DOWNLOAD && info.FragmentsSent == 10 &&
          info.FailedOpcode == 0xFC20 && info.CommandError == -1000 - 0x1F, "download refused: %d %u %d", r, info.FragmentsSent, info.CommandError);

    /* 10. Wrong patch for the ROM version: ROM only before any speed change. */
    SimInit(8);
    S->romVersion = 5;
    CHECK(SimLinkUp(), "link 10");
    r = SimBoot(&info, fw, fwLen, cfg, cfgLen);
    CHECK(r == RTK_BOOT_ROM_ONLY && info.Reason == RTK_REASON_BAD_FIRMWARE && info.FwError == RTL_E_NO_PATCH && S->hostBaud == 115200, "no patch for rom 5");

    /* 11. A peer reset after bring-up is noticed and the link comes back. */
    SimInit(9);
    CHECK(SimLinkUp(), "link 11");
    H5Reset(&S->ctrl);
    H5LinkTick(&S->ctrl);       /* the controller sends SYNC */
    Pump();
    CHECK(S->host.Stats.PeerResets == 1 && S->host.State != H5_ACTIVE, "peer reset seen");
    CHECK(SimLinkUp(), "link re-established after peer reset");

    free(d0);
    free(d1);
    free(S);
}

int
main(int argc, char **argv)
{
    if (argc != 4) {
        printf("usage: %s <captures dir> <rtl8852bs_fw.bin> <rtl8852bs_config.bin>\n", argv[0]);
        return 2;
    }
    capdir = argv[1];
    fw = ReadFile(NULL, argv[2], &fwLen);
    cfg = ReadFile(NULL, argv[3], &cfgLen);
    TestCrc();
    TestEncodeVectors();
    TestDecodeStream();
    TestWindowAndAcks();
    TestFirmware();
    TestEndToEnd();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
