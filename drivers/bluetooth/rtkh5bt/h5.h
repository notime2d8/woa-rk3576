/*
 * h5.h - Bluetooth Three-wire UART (H5) link layer
 *
 * The link layer of the Bluetooth Core specification's Three-wire UART
 * transport (Vol 4, Part D), as Realtek UART controllers speak it: SLIP
 * framing, the 4-byte packet header with its checksum, the optional CRC,
 * reliable packets with a 3-bit sequence number and a sliding window, and
 * the link-establishment handshake (SYNC, SYNC RESPONSE, CONFIG, CONFIG
 * RESPONSE) and the sleep messages.
 *
 * Ported from Linux drivers/bluetooth/hci_h5.c (Copyright (c) 2012 Intel
 * Corporation, GPL-2.0-or-later): the same state machine, the same
 * configuration field, the same acknowledgement and retransmission rules.
 * This file has no operating-system dependency: the driver gives it two
 * callbacks (deliver a packet, emit bytes) and calls it under one lock, and
 * the host tests (tests/) build it with clang.
 *
 * Copyright (c) 2026 RG Vita Pro Windows port contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#pragma once

#include "rtktypes.h"

#define H5_PKT_ACK          0x00    /* pure acknowledgement */
#define H5_PKT_COMMAND      0x01
#define H5_PKT_ACL          0x02
#define H5_PKT_SCO          0x03
#define H5_PKT_EVENT        0x04
#define H5_PKT_ISO          0x05
#define H5_PKT_VENDOR       0x0E
#define H5_PKT_LINK         0x0F

#define H5_SLIP_DELIMITER   0xC0
#define H5_SLIP_ESC         0xDB
#define H5_SLIP_ESC_DELIM   0xDC
#define H5_SLIP_ESC_ESC     0xDD

#define H5_HDR_SEQ(h)       ((h)[0] & 0x07)
#define H5_HDR_ACK(h)       (((h)[0] >> 3) & 0x07)
#define H5_HDR_CRC(h)       (((h)[0] >> 6) & 0x01)
#define H5_HDR_RELIABLE(h)  (((h)[0] >> 7) & 0x01)
#define H5_HDR_TYPE(h)      ((h)[1] & 0x0F)
#define H5_HDR_LEN(h)       ((((h)[1] >> 4) & 0x0F) + ((u32)(h)[2] << 4))

/* Largest HCI payload carried here: an ACL packet of 1021 data bytes (the
 * RTL8852B's ACL buffer) plus its 4-byte header, or an event of 255
 * parameters plus 2. The H5 length field itself allows 4095. */
#define H5_MAX_PAYLOAD      1100
/* A received frame: header, payload, CRC. Longer frames are dropped. */
#define H5_RX_MAX           (4 + H5_MAX_PAYLOAD + 2)
/* Worst case encoded frame: every byte escaped, plus two delimiters. */
#define H5_ENCODED_MAX(len) (((len) + 6) * 2 + 2)

#define H5_WINDOW_MAX       4       /* hci_h5.c's H5_TX_WIN_MAX */

typedef enum _H5_STATE {
    H5_UNINITIALIZED = 0,   /* sending SYNC */
    H5_INITIALIZED,         /* got SYNC RESPONSE, sending CONFIG */
    H5_ACTIVE,              /* got CONFIG RESPONSE */
} H5_STATE;

typedef enum _H5_SLEEP {
    H5_AWAKE = 0,
    H5_SLEEPING,
    H5_WAKING_UP,
} H5_SLEEP;

/* A packet that has been sent reliably and not yet acknowledged. */
typedef struct _H5_UNACK {
    u8      Type;
    u8      Seq;
    u16     Length;
    u8      Data[H5_MAX_PAYLOAD];
} H5_UNACK;

typedef struct _H5_STATS {
    u32     RxFrames;           /* frames with a good header (and CRC) */
    u32     RxBadHeader;        /* header checksum wrong */
    u32     RxBadCrc;
    u32     RxBadEscape;
    u32     RxShort;            /* delimiter before the length was reached */
    u32     RxTooLong;          /* length above H5_MAX_PAYLOAD */
    u32     RxOutOfOrder;       /* reliable packet with an unexpected seq */
    u32     RxNotActive;        /* HCI packet before the link was up */
    u32     RxDelivered;        /* HCI packets handed up */
    u32     TxFrames;
    u32     TxReliable;
    u32     TxAcks;             /* pure acknowledgements */
    u32     TxEmitFailed;       /* the UART ring had no room */
    u32     Retransmits;        /* packets sent again after the timeout */
    u32     InvalidAcks;        /* acknowledgement outside the window */
    u32     PeerResets;         /* SYNC while active */
    u32     LinkRx;             /* link-control packets received */
} H5_STATS;

/* Hands one HCI packet (H5 header removed) up. Type is H5_PKT_*. */
typedef void H5_DELIVER_FN(void *Context, u8 Type, const u8 *Data, u32 Length);
/* Writes one encoded frame to the line, all or nothing. */
typedef BOOL8 H5_EMIT_FN(void *Context, const u8 *Bytes, u32 Length);

typedef struct _H5_LINK {
    /* Set by H5Init. */
    void           *Context;
    H5_DELIVER_FN  *Deliver;
    H5_EMIT_FN     *Emit;
    u8              WantWindow;     /* sliding window we offer, 1..H5_WINDOW_MAX */
    BOOL8           RequestCrc;     /* ask the peer for CRC in CONFIG */
    BOOL8           TxCrcAllowed;   /* add a CRC to our reliable packets if the peer agreed */
    BOOL8           ConfRspField;   /* put our configuration field in CONFIG RESPONSE
                                     * (the spec and Realtek controllers do; hci_h5.c does not) */

    H5_STATE        State;
    H5_SLEEP        Sleep;
    u8              TxSeq;          /* next sequence number to send */
    u8              TxAck;          /* next sequence number expected from the peer */
    u8              RxAck;          /* last acknowledgement number received */
    u8              TxWin;          /* window in use */
    BOOL8           TxCrc;          /* send CRCs */
    BOOL8           AckPending;     /* a reliable packet came in and is not acknowledged yet */
    BOOL8           PeerCrc;        /* the peer's CONFIG RESPONSE asked for CRC */
    u8              PeerConfig;     /* configuration field of the CONFIG RESPONSE */

    /* Unacknowledged reliable packets, oldest first. */
    H5_UNACK        Unack[H5_WINDOW_MAX];
    u8              UnackHead;
    u8              UnackCount;

    /* Receiver. */
    u8              Rx[H5_RX_MAX];
    u32             RxLen;          /* bytes in Rx */
    u32             RxWant;         /* bytes the current frame should have, 0 = header not yet read */
    BOOL8           RxInFrame;      /* seen an opening delimiter */
    BOOL8           RxEscape;
    /* Encoding buffer for one outgoing frame. */
    u8              Tx[H5_ENCODED_MAX(H5_MAX_PAYLOAD)];

    H5_STATS        Stats;
} H5_LINK;

/* CRC-CCITT as H5 uses it: reflected polynomial 0x8408, initial 0xFFFF,
 * no final XOR, then bit-reversed and sent most significant byte first. */
u16  H5Crc(const u8 *Data, u32 Length, u16 Crc);
u16  H5BitRev16(u16 Value);

/* Encodes one frame into Out (H5_ENCODED_MAX(Length) bytes); returns its
 * length. Header byte 0 is given whole (seq, ack, crc and reliable bits). */
u32  H5EncodeFrame(u8 *Out, u32 OutMax, u8 Hdr0, u8 Type, const u8 *Data, u32 Length);

void H5Init(H5_LINK *L, void *Context, H5_DELIVER_FN *Deliver, H5_EMIT_FN *Emit);
/* Back to UNINITIALIZED: sequence numbers 0, window and receiver cleared. */
void H5Reset(H5_LINK *L);

/* Feeds received line bytes. Delivers HCI packets and answers link
 * control as it goes. */
void H5Receive(H5_LINK *L, const u8 *Bytes, u32 Length);

/* Link establishment tick (every 100 ms while not active, as
 * h5_timed_event): SYNC or CONFIG. */
void H5LinkTick(H5_LINK *L);

/* Reliable send (commands, ACL). FALSE if the link is not active, the
 * window is full or the packet is too long. The packet is kept until
 * acknowledged; H5Retransmit sends it again. */
BOOL8 H5SendReliable(H5_LINK *L, u8 Type, const u8 *Data, u32 Length);
/* Unreliable send (SCO, ISO, link control). */
BOOL8 H5SendUnreliable(H5_LINK *L, u8 Type, const u8 *Data, u32 Length);
BOOL8 H5WindowFull(const H5_LINK *L);
/* Sends every unacknowledged packet again (the 250 ms timer). Returns how
 * many. */
u32  H5Retransmit(H5_LINK *L);
/* Sends a pure acknowledgement if one is owed. */
void H5FlushAck(H5_LINK *L);
/* Wakes a sleeping peer before data is sent; TRUE when it may be sent. */
BOOL8 H5ReadyToSend(H5_LINK *L);
