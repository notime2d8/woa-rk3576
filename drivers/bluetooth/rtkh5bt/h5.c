/*
 * h5.c - Bluetooth Three-wire UART (H5) link layer; see h5.h
 *
 * Ported from Linux drivers/bluetooth/hci_h5.c (Copyright (c) 2012 Intel
 * Corporation, GPL-2.0-or-later). Behaviour kept from it, on purpose:
 *
 *  - CONFIG offers window 4 and asks for CRC (configuration field 0x14);
 *    CONFIG RESPONSE sets the window and the CRC flag from the peer's field.
 *  - Linux clears its CRC flag in h5_reset_rx(), which runs right after the
 *    CONFIG RESPONSE is handled, so in practice it never sends a CRC. That
 *    is what every Realtek controller on Linux is used to, so the CRC on
 *    transmit is off unless TxCrcAllowed is set (registry H5TxCrc). CRCs on
 *    received frames are always checked when the header says so.
 *  - A reliable frame with an unexpected sequence number is dropped and
 *    acknowledged again; a frame completes when its length is reached and
 *    the bytes up to the next delimiter are ignored.
 *  - Acknowledgements piggyback on the next frame sent; a pure
 *    acknowledgement goes out only when nothing else does.
 *  - SYNC or SYNC RESPONSE while active means the peer has reset.
 *
 * One change: a CONFIG received while already active gets a CONFIG
 * RESPONSE but no CONFIG of our own (hci_h5.c sends both every time).
 * Realtek's own rtk_hciattach H5 code answers the same way.
 *
 * Copyright (c) 2026 RG Vita Pro Windows port contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "h5.h"

static const u8 H5SyncReq[2]   = { 0x01, 0x7E };
static const u8 H5SyncRsp[2]   = { 0x02, 0x7D };
static const u8 H5ConfReq[2]   = { 0x03, 0xFC };
static const u8 H5ConfRsp[2]   = { 0x04, 0x7B };
static const u8 H5WakeupReq[2] = { 0x05, 0xFA };
static const u8 H5WokenReq[2]  = { 0x06, 0xF9 };
static const u8 H5SleepReq[2]  = { 0x07, 0x78 };

u16
H5BitRev16(u16 Value)
{
    u16 r = 0;
    int i;

    for (i = 0; i < 16; i++) {
        r = (u16)((r << 1) | (Value & 1));
        Value >>= 1;
    }
    return r;
}

/* Linux lib/crc-ccitt.c: reflected CCITT, polynomial 0x8408. */
u16
H5Crc(const u8 *Data, u32 Length, u16 Crc)
{
    u32 i;
    int b;

    for (i = 0; i < Length; i++) {
        Crc ^= Data[i];
        for (b = 0; b < 8; b++) {
            Crc = (u16)((Crc & 1) ? ((Crc >> 1) ^ 0x8408) : (Crc >> 1));
        }
    }
    return Crc;
}

static u32
SlipPut(u8 *Out, u32 Pos, u32 Max, u8 C)
{
    if (C == H5_SLIP_DELIMITER || C == H5_SLIP_ESC) {
        if (Pos + 2 > Max) {
            return 0;
        }
        Out[Pos++] = H5_SLIP_ESC;
        Out[Pos++] = (C == H5_SLIP_DELIMITER) ? H5_SLIP_ESC_DELIM : H5_SLIP_ESC_ESC;
        return Pos;
    }
    if (Pos + 1 > Max) {
        return 0;
    }
    Out[Pos++] = C;
    return Pos;
}

u32
H5EncodeFrame(u8 *Out, u32 OutMax, u8 Hdr0, u8 Type, const u8 *Data, u32 Length)
{
    u8 hdr[4];
    u32 pos = 0, i;

    if (Length > 0xFFF || OutMax < 2) {
        return 0;
    }
    hdr[0] = Hdr0;
    hdr[1] = (u8)((Type & 0x0F) | ((Length & 0x0F) << 4));
    hdr[2] = (u8)(Length >> 4);
    hdr[3] = (u8)~((hdr[0] + hdr[1] + hdr[2]) & 0xFF);

    Out[pos++] = H5_SLIP_DELIMITER;
    for (i = 0; i < 4; i++) {
        if ((pos = SlipPut(Out, pos, OutMax, hdr[i])) == 0) {
            return 0;
        }
    }
    for (i = 0; i < Length; i++) {
        if ((pos = SlipPut(Out, pos, OutMax, Data[i])) == 0) {
            return 0;
        }
    }
    if (Hdr0 & 0x40) {
        u16 crc = H5Crc(hdr, 4, 0xFFFF);
        crc = H5BitRev16(H5Crc(Data, Length, crc));
        if ((pos = SlipPut(Out, pos, OutMax, (u8)(crc >> 8))) == 0 ||
            (pos = SlipPut(Out, pos, OutMax, (u8)crc)) == 0) {
            return 0;
        }
    }
    if (pos + 1 > OutMax) {
        return 0;
    }
    Out[pos++] = H5_SLIP_DELIMITER;
    return pos;
}

static void
RxRestart(H5_LINK *L, BOOL8 InFrame)
{
    L->RxLen = 0;
    L->RxWant = 0;
    L->RxEscape = FALSE;
    L->RxInFrame = InFrame;
}

void
H5Reset(H5_LINK *L)
{
    L->State = H5_UNINITIALIZED;
    L->Sleep = H5_AWAKE;
    L->TxSeq = 0;
    L->TxAck = 0;
    L->RxAck = 0;
    L->TxWin = L->WantWindow;
    L->TxCrc = FALSE;
    L->AckPending = FALSE;
    L->PeerCrc = FALSE;
    L->PeerConfig = 0;
    L->UnackHead = 0;
    L->UnackCount = 0;
    RxRestart(L, FALSE);
}

void
H5Init(H5_LINK *L, void *Context, H5_DELIVER_FN *Deliver, H5_EMIT_FN *Emit)
{
    u8 *p = (u8 *)L;
    u32 i;

    for (i = 0; i < sizeof(*L); i++) {
        p[i] = 0;
    }
    L->Context = Context;
    L->Deliver = Deliver;
    L->Emit = Emit;
    L->WantWindow = H5_WINDOW_MAX;
    L->RequestCrc = TRUE;
    L->TxCrcAllowed = FALSE;
    H5Reset(L);
}

static u8
ConfigField(const H5_LINK *L)
{
    /* Sliding window size (bits 0-2) and CRC request (bit 4). */
    return (u8)((L->WantWindow & 0x07) | (L->RequestCrc ? 0x10 : 0));
}

/* Encodes and emits one frame; the acknowledgement rides along. */
static BOOL8
SendFrame(H5_LINK *L, BOOL8 Reliable, u8 Seq, u8 Type, const u8 *Data, u32 Length)
{
    u8 hdr0 = (u8)(L->TxAck << 3);
    u32 n;

    if (Reliable) {
        hdr0 |= 0x80 | (L->TxCrc ? 0x40 : 0) | (Seq & 0x07);
    }
    n = H5EncodeFrame(L->Tx, sizeof(L->Tx), hdr0, Type, Data, Length);
    if (n == 0 || !L->Emit(L->Context, L->Tx, n)) {
        L->Stats.TxEmitFailed++;
        return FALSE;
    }
    L->AckPending = FALSE;
    L->Stats.TxFrames++;
    return TRUE;
}

BOOL8
H5SendUnreliable(H5_LINK *L, u8 Type, const u8 *Data, u32 Length)
{
    if (Length > H5_MAX_PAYLOAD) {
        return FALSE;
    }
    return SendFrame(L, FALSE, 0, Type, Data, Length);
}

static void
LinkControl(H5_LINK *L, const u8 *Msg, u32 Length)
{
    (void)H5SendUnreliable(L, H5_PKT_LINK, Msg, Length);
}

static void
SendConfig(H5_LINK *L)
{
    u8 conf[3];

    conf[0] = H5ConfReq[0];
    conf[1] = H5ConfReq[1];
    conf[2] = ConfigField(L);
    LinkControl(L, conf, 3);
}

BOOL8
H5WindowFull(const H5_LINK *L)
{
    return L->UnackCount >= L->TxWin || L->UnackCount >= H5_WINDOW_MAX;
}

BOOL8
H5SendReliable(H5_LINK *L, u8 Type, const u8 *Data, u32 Length)
{
    H5_UNACK *u;

    if (L->State != H5_ACTIVE || Length > H5_MAX_PAYLOAD || H5WindowFull(L)) {
        return FALSE;
    }
    u = &L->Unack[(L->UnackHead + L->UnackCount) % H5_WINDOW_MAX];
    u->Type = Type;
    u->Seq = L->TxSeq;
    u->Length = (u16)Length;
    if (Length != 0) {
        RTK_MEMCPY(u->Data, Data, Length);
    }
    L->UnackCount++;
    L->TxSeq = (u8)((L->TxSeq + 1) & 0x07);
    L->Stats.TxReliable++;
    /* Kept even if the line is full now: the retransmission sends it. */
    (void)SendFrame(L, TRUE, u->Seq, u->Type, u->Data, u->Length);
    return TRUE;
}

u32
H5Retransmit(H5_LINK *L)
{
    u32 i, n = 0;

    if (L->Sleep != H5_AWAKE) {
        return 0;
    }
    for (i = 0; i < L->UnackCount; i++) {
        H5_UNACK *u = &L->Unack[(L->UnackHead + i) % H5_WINDOW_MAX];
        if (SendFrame(L, TRUE, u->Seq, u->Type, u->Data, u->Length)) {
            n++;
        }
    }
    L->Stats.Retransmits += n;
    return n;
}

void
H5FlushAck(H5_LINK *L)
{
    if (L->AckPending && L->Sleep == H5_AWAKE) {
        if (SendFrame(L, FALSE, 0, H5_PKT_ACK, NULL, 0)) {
            L->Stats.TxAcks++;
        }
    }
}

BOOL8
H5ReadyToSend(H5_LINK *L)
{
    if (L->Sleep == H5_AWAKE) {
        return TRUE;
    }
    if (L->Sleep == H5_SLEEPING) {
        L->Sleep = H5_WAKING_UP;
        LinkControl(L, H5WakeupReq, 2);
    }
    return FALSE;
}

void
H5LinkTick(H5_LINK *L)
{
    switch (L->State) {
    case H5_UNINITIALIZED:
        LinkControl(L, H5SyncReq, 2);
        break;
    case H5_INITIALIZED:
        SendConfig(L);
        break;
    case H5_ACTIVE:
        /* hci_h5.c: a peer that has not answered the wakeup is asked again. */
        if (L->Sleep == H5_WAKING_UP) {
            L->Sleep = H5_SLEEPING;
            (void)H5ReadyToSend(L);
        }
        break;
    }
}

/* Drops acknowledged packets from the front of the window. */
static void
Cull(H5_LINK *L)
{
    u8 still = (u8)((L->TxSeq - L->RxAck) & 0x07);

    if (still > L->UnackCount) {
        L->Stats.InvalidAcks++;
        return;
    }
    while (L->UnackCount > still) {
        L->UnackHead = (u8)((L->UnackHead + 1) % H5_WINDOW_MAX);
        L->UnackCount--;
    }
}

static void
PeerReset(H5_LINK *L)
{
    u8 window = L->WantWindow;

    L->Stats.PeerResets++;
    H5Reset(L);
    L->WantWindow = window;
    /* H5Reset left the receiver waiting for a delimiter; the frame being
     * handled is complete, so that is right. */
}

static void
HandleLink(H5_LINK *L, const u8 *Data, u32 Length)
{
    L->Stats.LinkRx++;
    if (Length < 2) {
        return;
    }
    if (!RTK_MEMCMP(Data, H5SyncReq, 2)) {
        if (L->State == H5_ACTIVE) {
            PeerReset(L);
        }
        LinkControl(L, H5SyncRsp, 2);
    } else if (!RTK_MEMCMP(Data, H5SyncRsp, 2)) {
        if (L->State == H5_ACTIVE) {
            PeerReset(L);
        }
        L->State = H5_INITIALIZED;
        SendConfig(L);
    } else if (!RTK_MEMCMP(Data, H5ConfReq, 2)) {
        if (L->ConfRspField) {
            u8 rsp[3];
            rsp[0] = H5ConfRsp[0];
            rsp[1] = H5ConfRsp[1];
            rsp[2] = ConfigField(L);
            LinkControl(L, rsp, 3);
        } else {
            LinkControl(L, H5ConfRsp, 2);
        }
        /* hci_h5.c always sends its own CONFIG here too. Once active it is
         * not needed (the peer has already answered ours), and two peers
         * that both did it would bounce CONFIG forever. */
        if (L->State != H5_ACTIVE) {
            SendConfig(L);
        }
    } else if (!RTK_MEMCMP(Data, H5ConfRsp, 2)) {
        if (Length > 2) {
            u8 win = (u8)(Data[2] & 0x07);
            L->PeerConfig = Data[2];
            L->PeerCrc = (Data[2] & 0x10) != 0;
            if (win == 0) {
                win = 1;
            }
            if (win > H5_WINDOW_MAX) {
                win = H5_WINDOW_MAX;
            }
            L->TxWin = win;
        }
        L->TxCrc = (BOOL8)(L->TxCrcAllowed && L->PeerCrc);
        L->State = H5_ACTIVE;
    } else if (!RTK_MEMCMP(Data, H5SleepReq, 2)) {
        L->Sleep = H5_SLEEPING;
    } else if (!RTK_MEMCMP(Data, H5WokenReq, 2)) {
        L->Sleep = H5_AWAKE;
    } else if (!RTK_MEMCMP(Data, H5WakeupReq, 2)) {
        L->Sleep = H5_AWAKE;
        LinkControl(L, H5WokenReq, 2);
    }
}

static void
CompleteFrame(H5_LINK *L)
{
    const u8 *hdr = L->Rx;
    u32 len = H5_HDR_LEN(hdr);

    if (H5_HDR_CRC(hdr)) {
        u16 crc = H5BitRev16(H5Crc(L->Rx, 4 + len, 0xFFFF));
        u16 got = (u16)((L->Rx[4 + len] << 8) | L->Rx[5 + len]);
        if (crc != got) {
            L->Stats.RxBadCrc++;
            return;
        }
    }
    L->Stats.RxFrames++;
    if (H5_HDR_RELIABLE(hdr)) {
        L->TxAck = (u8)((L->TxAck + 1) & 0x07);
        L->AckPending = TRUE;
    }
    L->RxAck = (u8)H5_HDR_ACK(hdr);
    Cull(L);

    switch (H5_HDR_TYPE(hdr)) {
    case H5_PKT_COMMAND:    /* only a controller gets these (tests) */
    case H5_PKT_EVENT:
    case H5_PKT_ACL:
    case H5_PKT_SCO:
    case H5_PKT_ISO:
        L->Stats.RxDelivered++;
        L->Deliver(L->Context, (u8)H5_HDR_TYPE(hdr), L->Rx + 4, len);
        break;
    case H5_PKT_LINK:
        HandleLink(L, L->Rx + 4, len);
        break;
    default:
        break;      /* pure acknowledgement, vendor: nothing more */
    }
}

/* The first four bytes are in: check them as h5_rx_3wire_hdr does. */
static BOOL8
CheckHeader(H5_LINK *L)
{
    const u8 *hdr = L->Rx;
    u32 len;

    if (((hdr[0] + hdr[1] + hdr[2] + hdr[3]) & 0xFF) != 0xFF) {
        L->Stats.RxBadHeader++;
        return FALSE;
    }
    if (H5_HDR_RELIABLE(hdr) && H5_HDR_SEQ(hdr) != L->TxAck) {
        L->Stats.RxOutOfOrder++;
        L->AckPending = TRUE;     /* tell the peer again what we expect */
        return FALSE;
    }
    if (L->State != H5_ACTIVE && H5_HDR_TYPE(hdr) != H5_PKT_LINK) {
        L->Stats.RxNotActive++;
        return FALSE;
    }
    len = H5_HDR_LEN(hdr);
    if (len > H5_MAX_PAYLOAD) {
        L->Stats.RxTooLong++;
        return FALSE;
    }
    L->RxWant = 4 + len + (H5_HDR_CRC(hdr) ? 2 : 0);
    return TRUE;
}

void
H5Receive(H5_LINK *L, const u8 *Bytes, u32 Length)
{
    u32 i;

    for (i = 0; i < Length; i++) {
        u8 c = Bytes[i];

        if (!L->RxInFrame) {
            /* Hunting: everything up to a delimiter is ignored. */
            if (c == H5_SLIP_DELIMITER) {
                RxRestart(L, TRUE);
            }
            continue;
        }
        if (c == H5_SLIP_DELIMITER) {
            if (L->RxLen != 0) {
                L->Stats.RxShort++;
            }
            RxRestart(L, TRUE);     /* this delimiter opens the next frame */
            continue;
        }
        if (L->RxEscape) {
            L->RxEscape = FALSE;
            if (c == H5_SLIP_ESC_DELIM) {
                c = H5_SLIP_DELIMITER;
            } else if (c == H5_SLIP_ESC_ESC) {
                c = H5_SLIP_ESC;
            } else {
                L->Stats.RxBadEscape++;
                RxRestart(L, FALSE);
                continue;
            }
        } else if (c == H5_SLIP_ESC) {
            L->RxEscape = TRUE;
            continue;
        }

        L->Rx[L->RxLen++] = c;
        if (L->RxLen == 4 && !CheckHeader(L)) {
            RxRestart(L, FALSE);
            continue;
        }
        if (L->RxWant != 0 && L->RxLen == L->RxWant) {
            CompleteFrame(L);
            /* Whatever follows until the next delimiter is not ours. */
            RxRestart(L, FALSE);
        }
    }
}
