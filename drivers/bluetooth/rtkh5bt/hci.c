/*
 * hci.c - the H5 link on the UART, the RTL8852BS bring-up, and the BthX
 * DDI the in-box BthMini talks to.
 *
 * Bring-up, as Linux hci_h5.c (h5_btrtl_open, h5_btrtl_setup) and btrtl.c
 * do it:
 *
 *   1. UART at 115200 8E1, no flow control. BT_REG_ON and BT_WAKE low,
 *      100 ms; high, 500 ms ("the controller needs up to 500ms to wakeup").
 *   2. H5 link establishment: SYNC every 100 ms until SYNC RESPONSE, then
 *      CONFIG every 100 ms until CONFIG RESPONSE (the link timer does it).
 *   3. rtkboot.c: identify (0xFC61, Read Local Version), ROM version
 *      (0xFC6D), key ID; speed from the config file (0xFC17), host UART
 *      follows with flow control; download patch + config in 252-byte
 *      0xFC20 fragments; Read Local Version again; HCI_Reset; BD_ADDR.
 *   4. If the controller stopped answering half-way, power-cycle and come
 *      up on the ROM firmware at 115200 instead, so Bluetooth at least
 *      starts and the registry shows why.
 *
 * Then a child for BthMini is enumerated; BthMini's HCI commands and ACL
 * go out as H5 reliable packets, events and ACL come back through the H5
 * receiver. A 50 ms timer runs link establishment, the 250 ms
 * retransmission and the wake-up retries.
 *
 * Locks, outermost first: TxLock, PacketLock (the H5 link and the packet
 * FIFOs), the interrupt lock (UART rings). Requests are never completed
 * with a lock held (see the comment before FillRead).
 *
 * The BthX part is woa-rk3576 bcm4345bt's hci.c; the H4 parser and the
 * Broadcom bring-up are replaced.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * Copyright (c) 2026 RG Vita Pro Windows port contributors
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "rtkh5bt.h"

/* Packet types BthMini may write and may ask to read. */
#define BT_VALID_WRITE_TYPE(t)  ((ULONG)(t) == (ULONG)HciPacketCommand || (ULONG)(t) == (ULONG)HciPacketAclData)
#define BT_VALID_READ_TYPE(t)   ((ULONG)(t) == (ULONG)HciPacketEvent || (ULONG)(t) == (ULONG)HciPacketAclData)

static ULONG64
NowMs(VOID)
{
    return KeQueryInterruptTime() / 10000ULL;
}

/* ------------------------------------------------------------ packets */

static VOID
FifoInit(_Out_ BT_PACKET_FIFO *F, _In_ BT_PACKET_SLOT *Slots, _In_ ULONG Capacity)
{
    F->Head = 0;
    F->Count = 0;
    F->Capacity = Capacity;
    F->Dropped = 0;
    F->Slots = Slots;
}

/* PacketLock held. Keeps the newest packets: on overflow the oldest goes. */
static VOID
FifoPush(_Inout_ BT_PACKET_FIFO *F, _In_reads_bytes_(Length) const UCHAR *Data, _In_ ULONG Length)
{
    BT_PACKET_SLOT *s;

    if (Length > BT_MAX_FRAME) {
        F->Dropped++;
        return;
    }
    if (F->Count == F->Capacity) {
        F->Head = (F->Head + 1) % F->Capacity;
        F->Count--;
        F->Dropped++;
    }
    s = &F->Slots[(F->Head + F->Count) % F->Capacity];
    s->Length = Length;
    RtlCopyMemory(s->Data, Data, Length);
    F->Count++;
}

/* Bring-up: is this the answer to the command we are waiting for? */
static BOOLEAN
SyncMatch(_In_ PBT_DEVICE_CONTEXT Ctx, _In_reads_bytes_(Length) const UCHAR *Ev, _In_ ULONG Length)
{
    USHORT op;

    if (Ctx->SyncOpcode == 0 || Length < 2) {
        return FALSE;
    }
    if (Ev[0] == HCI_EV_CMD_COMPLETE && Length >= 5) {
        op = (USHORT)(Ev[3] | (Ev[4] << 8));
    } else if (Ev[0] == HCI_EV_CMD_STATUS && Length >= 6) {
        op = (USHORT)(Ev[4] | (Ev[5] << 8));
    } else {
        return FALSE;
    }
    return op == Ctx->SyncOpcode;
}

/* H5 deliver callback; PacketLock held. A whole HCI packet. */
static VOID
DeliverPacket(_In_ void *Context, _In_ u8 Type, _In_reads_bytes_(Length) const u8 *Data, _In_ u32 Length)
{
    PBT_DEVICE_CONTEXT Ctx = (PBT_DEVICE_CONTEXT)Context;

    if (Type == HCI_PKT_EVENT && Ctx->BringUp) {
        if (SyncMatch(Ctx, Data, Length)) {
            ULONG n = min(Length, (ULONG)sizeof(Ctx->SyncReply));
            RtlCopyMemory(Ctx->SyncReply, Data, n);
            Ctx->SyncReplyLength = n;
            Ctx->SyncOpcode = 0;
            KeSetEvent(&Ctx->SyncEvent, IO_NO_INCREMENT, FALSE);
        }
        return;     /* nobody above us yet */
    }
    if (!Ctx->Ready) {
        return;
    }
    if (Type == HCI_PKT_EVENT) {
        LONG ev = (LONG)Data[0] << 16;
        if (Data[0] == HCI_EV_CMD_COMPLETE && Length >= 5) {
            ev |= Data[3] | (Data[4] << 8);
        } else if (Data[0] == HCI_EV_CMD_STATUS && Length >= 6) {
            ev |= Data[4] | (Data[5] << 8);
        }
        InterlockedExchange(&Ctx->BxLastEvent, ev);
        FifoPush(&Ctx->Events, Data, Length);
    } else if (Type == HCI_PKT_ACL) {
        FifoPush(&Ctx->Acl, Data, Length);
    }
    /* SCO is not routed over HCI (HCI bypass); dropped if it comes. */
}

/* H5 emit callback; PacketLock held. */
static BOOL8
EmitBytes(_In_ void *Context, _In_reads_bytes_(Length) const u8 *Bytes, _In_ u32 Length)
{
    return UartQueueBytes((PBT_DEVICE_CONTEXT)Context, Bytes, Length);
}

/* PacketLock held: note a new reliable packet or an acknowledgement, which
 * restarts the 250 ms retransmission wait. */
static VOID
NoteProgress(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    H5_LINK *l = &Ctx->Link;

    if (l->Stats.TxReliable != Ctx->ProgressTxReliable || l->UnackCount < Ctx->ProgressUnack) {
        Ctx->ProgressTime = NowMs();
    }
    Ctx->ProgressTxReliable = l->Stats.TxReliable;
    Ctx->ProgressUnack = l->UnackCount;
    if (l->Stats.PeerResets != Ctx->PeerResetsSeen) {
        Ctx->PeerResetsSeen = l->Stats.PeerResets;
        if (Ctx->Ready) {
            /* The controller restarted on its own and lost its patch. The
             * link comes back by itself (the timer sends SYNC again); the
             * HCI state above does not. Counted for the test report. */
            Ctx->PeerResetsAfterReady++;
        }
    }
}

VOID
BtLinkInit(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    ULONG window = BtReadSetting(Ctx->Device, L"H5Window", H5_WINDOW_MAX);

    H5Init(&Ctx->Link, Ctx, DeliverPacket, EmitBytes);
    Ctx->Link.WantWindow = (u8)((window >= 1 && window <= H5_WINDOW_MAX) ? window : H5_WINDOW_MAX);
    /* Registry H5TxCrc = 1: CRC on our reliable frames if the controller's
     * CONFIG RESPONSE asks for it. Off by default, which is what Linux
     * does in practice (see h5.c). */
    Ctx->Link.TxCrcAllowed = BtReadSetting(Ctx->Device, L"H5TxCrc", 0) != 0;
    Ctx->Link.ConfRspField = Ctx->Link.TxCrcAllowed;
    H5Reset(&Ctx->Link);
}

/* DPC, PacketLock held. */
VOID
BtParseBytes(_In_ PBT_DEVICE_CONTEXT Ctx, _In_reads_bytes_(Length) const UCHAR *Bytes, _In_ ULONG Length)
{
    H5Receive(&Ctx->Link, Bytes, Length);
    NoteProgress(Ctx);
    H5FlushAck(&Ctx->Link);
}

/*
 * Every 50 ms while the device is started. DISPATCH_LEVEL.
 */
VOID
BtEvtLinkTimer(_In_ WDFTIMER Timer)
{
    PBT_DEVICE_CONTEXT ctx = BtGetContext((WDFDEVICE)WdfTimerGetParentObject(Timer));
    ULONG64 now = NowMs();
    H5_LINK *l = &ctx->Link;

    WdfSpinLockAcquire(ctx->PacketLock);
    if (ctx->LinkEnabled) {
        if (l->State != H5_ACTIVE) {
            if (now - ctx->LinkTickTime >= BT_LINK_TICK_MS) {
                H5LinkTick(l);
                ctx->LinkTickTime = now;
            }
        } else {
            if (l->Sleep == H5_WAKING_UP && now - ctx->LinkTickTime >= 10) {
                H5LinkTick(l);
                ctx->LinkTickTime = now;
            }
            NoteProgress(ctx);
            if (l->UnackCount != 0 && now - ctx->ProgressTime >= BT_RETRANSMIT_MS) {
                (VOID)H5Retransmit(l);
                ctx->ProgressTime = now;
            }
        }
        H5FlushAck(l);
    }
    WdfSpinLockRelease(ctx->PacketLock);

    if (ctx->Ready) {
        BtServiceWrites(ctx);
        /* Counters to the registry about once a second, not every tick. */
        if (++ctx->TimerTicks % (1000 / BT_TIMER_MS) == 0) {
            BtStatsKick(ctx);
        }
    }
}

/* ------------------------------------------------------------- BthX I/O */

/*
 * No request is ever completed with PacketLock or TxLock held: BthMini
 * reissues a read or write from its completion routine, which calls back
 * into BtEvtIoDeviceControl on the same CPU, and taking the same spin lock
 * again there would spin forever (a DPC_WATCHDOG_VIOLATION). So the work
 * under a lock only fills buffers and records what to complete; the
 * completions happen after the release.
 */

/* PacketLock held. Copies the slot into the request; returns Information. */
static NTSTATUS
FillRead(_In_ WDFREQUEST Request, _In_ UCHAR Type, _In_ const BT_PACKET_SLOT *Slot, _Out_ ULONG_PTR *Info)
{
    PBTHX_HCI_READ_WRITE_CONTEXT out;
    size_t outLen;
    size_t need = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) + Slot->Length;

    *Info = 0;
    if (!NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, need, (PVOID *)&out, &outLen))) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    out->Type = Type;
    out->DataLen = Slot->Length;
    RtlCopyMemory(out->Data, Slot->Data, Slot->Length);
    *Info = need;
    return STATUS_SUCCESS;
}

#define BT_SERVICE_BATCH 8

/* Hand buffered packets to pended reads. IRQL <= DISPATCH_LEVEL. */
static VOID
ServiceOne(_In_ PBT_DEVICE_CONTEXT Ctx, _In_ WDFQUEUE Queue, _In_ BT_PACKET_FIFO *F, _In_ UCHAR Type)
{
    WDFREQUEST req[BT_SERVICE_BATCH];
    NTSTATUS st[BT_SERVICE_BATCH];
    ULONG_PTR info[BT_SERVICE_BATCH];
    ULONG n, i;

    do {
        n = 0;
        WdfSpinLockAcquire(Ctx->PacketLock);
        while (n < BT_SERVICE_BATCH && F->Count != 0 &&
               NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Queue, &req[n]))) {
            st[n] = FillRead(req[n], Type, &F->Slots[F->Head], &info[n]);
            F->Head = (F->Head + 1) % F->Capacity;
            F->Count--;
            n++;
        }
        WdfSpinLockRelease(Ctx->PacketLock);
        for (i = 0; i < n; i++) {
            WdfRequestCompleteWithInformation(req[i], st[i], info[i]);
            BtNoteDone(Ctx, BxReadHci);
        }
    } while (n == BT_SERVICE_BATCH);
}

VOID
BtServiceReads(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    ServiceOne(Ctx, Ctx->EventReadQueue, &Ctx->Events, (UCHAR)HciPacketEvent);
    ServiceOne(Ctx, Ctx->AclReadQueue, &Ctx->Acl, (UCHAR)HciPacketAclData);
}

/*
 * TxLock held. Returns FALSE when the H5 window or the UART ring has no
 * room (try later); otherwise TRUE with the status and Information to
 * complete with. A write is complete once it is in the H5 window: from
 * there the link layer delivers it, retransmitting as needed.
 */
static BOOLEAN
TryWrite(_In_ PBT_DEVICE_CONTEXT Ctx, _In_ WDFREQUEST Request, _Out_ NTSTATUS *Status, _Out_ ULONG_PTR *Info)
{
    PBTHX_HCI_READ_WRITE_CONTEXT in;
    PULONG out;
    size_t inLen, outLen;
    const size_t hdr = FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data);
    BOOLEAN sent = FALSE;

    *Info = 0;
    if (!NT_SUCCESS(WdfRequestRetrieveInputBuffer(Request, hdr, (PVOID *)&in, &inLen)) ||
        !NT_SUCCESS(WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID *)&out, &outLen)) ||
        inLen < hdr + (size_t)in->DataLen || in->DataLen > BT_MAX_FRAME || in->DataLen > H5_MAX_PAYLOAD ||
        !BT_VALID_WRITE_TYPE(in->Type)) {
        *Status = STATUS_INVALID_PARAMETER;
        return TRUE;
    }
    if (!Ctx->Ready) {
        *Status = STATUS_DEVICE_NOT_READY;
        return TRUE;
    }
    if (UartTxFree(Ctx) < H5_ENCODED_MAX(in->DataLen)) {
        return FALSE;
    }
    WdfSpinLockAcquire(Ctx->PacketLock);
    if (Ctx->Link.State == H5_ACTIVE && H5ReadyToSend(&Ctx->Link) && !H5WindowFull(&Ctx->Link)) {
        sent = H5SendReliable(&Ctx->Link, (u8)in->Type, in->Data, in->DataLen);
        NoteProgress(Ctx);
    }
    WdfSpinLockRelease(Ctx->PacketLock);
    if (!sent) {
        return FALSE;
    }
    if (in->Type == HCI_PKT_COMMAND && in->DataLen >= 2) {
        InterlockedExchange(&Ctx->BxLastCommand, in->Data[0] | (in->Data[1] << 8));
    }
    *out = in->DataLen;
    *Status = STATUS_SUCCESS;
    *Info = sizeof(ULONG);
    return TRUE;
}

/*
 * Every write goes through TxWaitQueue, in arrival order, and TxLock makes
 * taking one off the queue and putting it into the H5 window a single
 * step, so HCI commands and ACL packets reach the controller in the order
 * BthMini sent them. Never waits: a write that does not fit stays queued
 * and the DPC (an acknowledgement, the transmit ring draining) or the link
 * timer retries it. IRQL <= DISPATCH_LEVEL.
 */
VOID
BtServiceWrites(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    WDFREQUEST req[BT_SERVICE_BATCH];
    NTSTATUS st[BT_SERVICE_BATCH];
    ULONG_PTR info[BT_SERVICE_BATCH];
    ULONG n, i;
    BOOLEAN full;

    do {
        n = 0;
        full = FALSE;
        WdfSpinLockAcquire(Ctx->TxLock);
        while (n < BT_SERVICE_BATCH &&
               NT_SUCCESS(WdfIoQueueRetrieveNextRequest(Ctx->TxWaitQueue, &req[n]))) {
            if (!TryWrite(Ctx, req[n], &st[n], &info[n])) {
                if (!NT_SUCCESS(WdfRequestRequeue(req[n]))) {
                    st[n] = STATUS_INSUFFICIENT_RESOURCES;
                    info[n] = 0;
                    n++;
                }
                full = TRUE;
                break;
            }
            n++;
        }
        WdfSpinLockRelease(Ctx->TxLock);
        for (i = 0; i < n; i++) {
            WdfRequestCompleteWithInformation(req[i], st[i], info[i]);
            BtNoteDone(Ctx, BxWriteHci);
        }
    } while (n == BT_SERVICE_BATCH && !full);
}

/*
 * On stop: fail every pended read and write, outside any lock.
 * PASSIVE_LEVEL (D0Exit).
 */
VOID
BtCancelPending(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    WDFREQUEST req;
    WDFQUEUE q[3];
    ULONG i;

    q[0] = Ctx->TxWaitQueue;
    q[1] = Ctx->EventReadQueue;
    q[2] = Ctx->AclReadQueue;
    for (i = 0; i < 3; i++) {
        while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(q[i], &req))) {
            WdfRequestComplete(req, STATUS_DEVICE_NOT_READY);
        }
    }
    WdfSpinLockAcquire(Ctx->PacketLock);
    Ctx->Events.Count = 0;
    Ctx->Acl.Count = 0;
    WdfSpinLockRelease(Ctx->PacketLock);
}

/*
 * BthMini sends these as METHOD_NEITHER from kernel mode (0x410403 and up,
 * read from BthMini.sys); KMDF hands such buffers out as for a kernel
 * requestor. Every call is counted with the status returned, see BtNote.
 */
VOID
BtEvtIoDeviceControl(_In_ WDFQUEUE Queue, _In_ WDFREQUEST Request, _In_ size_t OutputBufferLength,
                     _In_ size_t InputBufferLength, _In_ ULONG IoControlCode)
{
    PBT_DEVICE_CONTEXT ctx = BtGetContext(WdfIoQueueGetDevice(Queue));
    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    BT_BX_INDEX idx = BxOther;
    ULONG_PTR info = 0;
    BOOLEAN pended = FALSE;
    PVOID buf = NULL;
    size_t len;

    switch (IoControlCode) {
    case IOCTL_BTHX_GET_VERSION:
        idx = BxGetVersion;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BTHX_VERSION), &buf, &len);
        if (NT_SUCCESS(status)) {
            *(BTHX_VERSION *)buf = Microsoft_BTHX_DDI_Version;
            info = sizeof(BTHX_VERSION);
        }
        break;

    case IOCTL_BTHX_SET_VERSION:
        idx = BxSetVersion;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(BTHX_VERSION), &buf, &len);
        if (NT_SUCCESS(status)) {
            InterlockedExchange(&ctx->BxSetVersion, (LONG)((BTHX_VERSION *)buf)->Version);
        }
        break;

    case IOCTL_BTHX_QUERY_CAPABILITIES:
        idx = BxQueryCaps;
        status = WdfRequestRetrieveOutputBuffer(Request, sizeof(BTHX_CAPABILITIES), &buf, &len);
        if (NT_SUCCESS(status)) {
            *(BTHX_CAPABILITIES *)buf = ctx->Caps;
            info = sizeof(BTHX_CAPABILITIES);
        }
        break;

    case IOCTL_BTHX_WRITE_HCI:
        idx = BxWriteHci;
        if (!ctx->Ready) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        status = WdfRequestForwardToIoQueue(Request, ctx->TxWaitQueue);
        pended = NT_SUCCESS(status);
        break;

    case IOCTL_BTHX_READ_HCI: {
        ULONG type;
        idx = BxReadHci;
        status = WdfRequestRetrieveInputBuffer(Request, sizeof(ULONG), &buf, &len);
        if (!NT_SUCCESS(status)) {
            break;
        }
        type = *(ULONG *)buf;
        if (!BT_VALID_READ_TYPE(type)) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        status = WdfRequestForwardToIoQueue(Request,
                     type == (ULONG)HciPacketEvent ? ctx->EventReadQueue : ctx->AclReadQueue);
        pended = NT_SUCCESS(status);
        break;
    }

    default:
        InterlockedExchange(&ctx->BxLastUnknown, (LONG)IoControlCode);
        break;
    }

    BtNote(ctx, idx, pended ? STATUS_PENDING : status, InputBufferLength, OutputBufferLength);
    if (pended) {
        if (idx == BxWriteHci) {
            BtServiceWrites(ctx);
        } else {
            BtServiceReads(ctx);
        }
        return;
    }
    WdfRequestCompleteWithInformation(Request, status, NT_SUCCESS(status) ? info : 0);
}

/* ------------------------------------------------------------- bring-up */

/*
 * One command, waited for. PASSIVE_LEVEL, bring-up only. Reply gets the
 * Command Complete return parameters (status first), or the Command Status
 * status byte. 0, -1 on timeout, -2 if it could not be sent.
 */
static int
OpCommand(_In_ void *Context, _In_ u16 Opcode, _In_reads_bytes_opt_(Length) const u8 *Params, _In_ u8 Length,
          _Out_writes_bytes_(ReplyMax) u8 *Reply, _In_ u32 ReplyMax, _Out_ u32 *ReplyLength)
{
    PBT_DEVICE_CONTEXT Ctx = (PBT_DEVICE_CONTEXT)Context;
    UCHAR frame[3 + 255];
    LARGE_INTEGER timeout;
    NTSTATUS status;
    BOOLEAN sent = FALSE;
    ULONG waited, n;

    *ReplyLength = 0;
    frame[0] = (UCHAR)(Opcode & 0xFF);
    frame[1] = (UCHAR)(Opcode >> 8);
    frame[2] = Length;
    if (Length != 0 && Params != NULL) {
        RtlCopyMemory(frame + 3, Params, Length);
    }

    /* The window can be full for a moment (unacknowledged packets). */
    for (waited = 0; !sent && waited < 500; waited++) {
        WdfSpinLockAcquire(Ctx->PacketLock);
        KeClearEvent(&Ctx->SyncEvent);
        Ctx->SyncReplyLength = 0;
        Ctx->SyncOpcode = Opcode;
        if (UartTxFree(Ctx) >= H5_ENCODED_MAX(3u + Length)) {
            sent = H5SendReliable(&Ctx->Link, HCI_PKT_COMMAND, frame, 3u + Length);
            NoteProgress(Ctx);
        }
        if (!sent) {
            Ctx->SyncOpcode = 0;
        }
        WdfSpinLockRelease(Ctx->PacketLock);
        if (!sent) {
            BtDelayMs(1);
        }
    }
    if (!sent) {
        BT_LOG("command 0x%04x: could not be sent (link state %u)", Opcode, Ctx->Link.State);
        return -2;
    }

    timeout.QuadPart = -10000LL * BT_CMD_TIMEOUT_MS;
    status = KeWaitForSingleObject(&Ctx->SyncEvent, Executive, KernelMode, FALSE, &timeout);
    WdfSpinLockAcquire(Ctx->PacketLock);
    if (status == STATUS_TIMEOUT) {
        Ctx->SyncOpcode = 0;
    }
    n = Ctx->SyncReplyLength;
    WdfSpinLockRelease(Ctx->PacketLock);
    if (status == STATUS_TIMEOUT) {
        BT_LOG("command 0x%04x: no answer in %u ms (line errors %lu, parity %lu, H5 bad crc %lu hdr %lu)",
               Opcode, BT_CMD_TIMEOUT_MS, Ctx->LineErrors, Ctx->ParityErrors,
               Ctx->Link.Stats.RxBadCrc, Ctx->Link.Stats.RxBadHeader);
        return -1;
    }

    /* Command Complete: 0E len ncmd op op params...; Command Status: 0F len status ncmd op op */
    if (Ctx->SyncReply[0] == HCI_EV_CMD_COMPLETE && n >= 5) {
        ULONG c = min(n - 5, ReplyMax);
        RtlCopyMemory(Reply, Ctx->SyncReply + 5, c);
        *ReplyLength = c;
    } else if (Ctx->SyncReply[0] == HCI_EV_CMD_STATUS && n >= 3 && ReplyMax >= 1) {
        Reply[0] = Ctx->SyncReply[2];
        *ReplyLength = 1;
    }
    return 0;
}

static int
OpSend(_In_ void *Context, _In_ u16 Opcode, _In_reads_bytes_opt_(Length) const u8 *Params, _In_ u8 Length)
{
    PBT_DEVICE_CONTEXT Ctx = (PBT_DEVICE_CONTEXT)Context;
    UCHAR frame[3 + 255];
    BOOLEAN sent;

    frame[0] = (UCHAR)(Opcode & 0xFF);
    frame[1] = (UCHAR)(Opcode >> 8);
    frame[2] = Length;
    if (Length != 0 && Params != NULL) {
        RtlCopyMemory(frame + 3, Params, Length);
    }
    WdfSpinLockAcquire(Ctx->PacketLock);
    sent = H5SendReliable(&Ctx->Link, HCI_PKT_COMMAND, frame, 3u + Length);
    NoteProgress(Ctx);
    WdfSpinLockRelease(Ctx->PacketLock);
    return sent ? 0 : -1;
}

static VOID
OpDelay(_In_ void *Context, _In_ u32 Ms)
{
    UNREFERENCED_PARAMETER(Context);
    BtDelayMs(Ms);
}

static int
OpSetHostBaud(_In_ void *Context, _In_ u32 Baud, _In_ BOOL8 FlowControl)
{
    PBT_DEVICE_CONTEXT Ctx = (PBT_DEVICE_CONTEXT)Context;
    ULONG div = (Ctx->UartClock + 8 * Baud) / (16 * Baud);

    /* Within 3 % or not at all: 24 MHz gives 1500000 exactly (divisor 1). */
    if (div == 0 || (Ctx->UartClock / (16 * div) > Baud + Baud / 33) ||
        (Ctx->UartClock / (16 * div) < Baud - Baud / 33)) {
        BT_LOG("%lu baud is not reachable from a %lu Hz UART clock", Baud, Ctx->UartClock);
        return -1;
    }
    (VOID)UartWaitTxIdle(Ctx, 100);
    UartSetBaud(Ctx, Baud);
    UartSetFlowControl(Ctx, FlowControl ? TRUE : FALSE);
    return 0;
}

static VOID
OpStep(_In_ void *Context, _In_ const char *Step)
{
    PBT_DEVICE_CONTEXT Ctx = (PBT_DEVICE_CONTEXT)Context;
    WCHAR w[64];
    ULONG i;

    for (i = 0; i < RTL_NUMBER_OF(w) - 1 && Step[i] != 0; i++) {
        w[i] = (WCHAR)Step[i];
    }
    w[i] = 0;
    {
        WCHAR full[80];
        if (NT_SUCCESS(RtlStringCchPrintfW(full, RTL_NUMBER_OF(full), L"BringUp: %ws", w))) {
            BtCrumb(Ctx, full);
        }
    }
}

/* Reads a whole file into paged memory. PASSIVE_LEVEL. */
static NTSTATUS
LoadFile(_In_ PBT_DEVICE_CONTEXT Ctx, _In_ PCWSTR ValueName, _In_ PCWSTR Default, _In_ ULONG MaxBytes,
         _Out_ WDFMEMORY *Memory, _Out_ ULONG *Length)
{
    DECLARE_UNICODE_STRING_SIZE(path, 260);
    UNICODE_STRING valueName;
    WDFKEY key = NULL;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION info;
    HANDLE file = NULL;
    WDF_OBJECT_ATTRIBUTES attr;
    PVOID buf = NULL;
    NTSTATUS status;

    *Memory = NULL;
    *Length = 0;

    RtlUnicodeStringCopyString(&path, Default);
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(Ctx->Device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        RtlInitUnicodeString(&valueName, ValueName);
        if (!NT_SUCCESS(WdfRegistryQueryUnicodeString(key, &valueName, NULL, &path))) {
            RtlUnicodeStringCopyString(&path, Default);
        }
        WdfRegistryClose(key);
    }

    InitializeObjectAttributes(&oa, &path, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    status = ZwCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                          FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                          NULL, 0);
    if (!NT_SUCCESS(status)) {
        BT_LOG("%wZ: open failed 0x%08X", &path, status);
        return status;
    }
    status = ZwQueryInformationFile(file, &iosb, &info, sizeof(info), FileStandardInformation);
    if (NT_SUCCESS(status) &&
        (info.EndOfFile.QuadPart <= 0 || info.EndOfFile.QuadPart > MaxBytes)) {
        status = STATUS_INVALID_IMAGE_FORMAT;
    }
    if (NT_SUCCESS(status)) {
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        attr.ParentObject = Ctx->Device;
        status = WdfMemoryCreate(&attr, PagedPool, BT_POOL_TAG, (size_t)info.EndOfFile.QuadPart, Memory, &buf);
    }
    if (NT_SUCCESS(status)) {
        status = ZwReadFile(file, NULL, NULL, NULL, &iosb, buf, (ULONG)info.EndOfFile.QuadPart, NULL, NULL);
        if (NT_SUCCESS(status) && iosb.Information != (ULONG_PTR)info.EndOfFile.QuadPart) {
            status = STATUS_END_OF_FILE;
        }
        if (!NT_SUCCESS(status)) {
            WdfObjectDelete(*Memory);
            *Memory = NULL;
        } else {
            *Length = (ULONG)info.EndOfFile.QuadPart;
            BT_LOG("%wZ: %lu bytes", &path, *Length);
        }
    }
    ZwClose(file);
    return status;
}

/* Power-cycle the module and bring the H5 link up at 115200. PASSIVE_LEVEL. */
static NTSTATUS
PowerOnAndSync(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    ULONG waited;
    ULONG64 start;

    WdfSpinLockAcquire(Ctx->PacketLock);
    Ctx->LinkEnabled = FALSE;
    WdfSpinLockRelease(Ctx->PacketLock);

    BtPower(Ctx, FALSE);
    BtDelayMs(100);
    UartFlush(Ctx);
    UartSetBaud(Ctx, BT_INIT_BAUD);
    UartSetFlowControl(Ctx, FALSE);
    BtPower(Ctx, TRUE);
    BtDelayMs(500);

    WdfSpinLockAcquire(Ctx->PacketLock);
    H5Reset(&Ctx->Link);
    Ctx->PeerResetsSeen = Ctx->Link.Stats.PeerResets;
    Ctx->LinkTickTime = 0;      /* SYNC on the next timer tick */
    Ctx->LinkEnabled = TRUE;
    WdfSpinLockRelease(Ctx->PacketLock);

    start = NowMs();
    for (waited = 0; waited < BT_SYNC_TIMEOUT_MS; waited += 10) {
        if (Ctx->Link.State == H5_ACTIVE) {
            BtRecordStatus(Ctx, L"H5SyncMs", (ULONG)(NowMs() - start));
            BtRecordStatus(Ctx, L"H5PeerConfig", Ctx->Link.PeerConfig);
            BtRecordStatus(Ctx, L"H5Window", Ctx->Link.TxWin);
            BT_LOG("H5 link up after %lu ms: window %u, peer config 0x%02x",
                   (ULONG)(NowMs() - start), Ctx->Link.TxWin, Ctx->Link.PeerConfig);
            return STATUS_SUCCESS;
        }
        BtDelayMs(10);
    }
    BtRecordStatus(Ctx, L"H5SyncMs", 0xFFFFFFFF);
    BtRecordStatus(Ctx, L"H5SyncState", Ctx->Link.State);
    BtRecordStatus(Ctx, L"H5LinkRx", Ctx->Link.Stats.LinkRx);
    BT_LOG("H5 link not up after %u ms (state %u, %lu bytes received, %lu link packets, line errors %lu)",
           BT_SYNC_TIMEOUT_MS, Ctx->Link.State, Ctx->RxBytes, Ctx->Link.Stats.LinkRx, Ctx->LineErrors);
    return STATUS_IO_TIMEOUT;
}

static VOID
RecordBoot(_In_ PBT_DEVICE_CONTEXT Ctx, _In_ const RTK_BOOT_INFO *B)
{
    BtRecordStatus(Ctx, L"BootResult", (ULONG)B->Result);
    BtRecordStatus(Ctx, L"BootReason", (ULONG)B->Reason);
    BtRecordString(Ctx, L"BootReasonText", RtkReasonName(B->Reason), (ULONG)strlen(RtkReasonName(B->Reason)));
    BtRecordStatus(Ctx, L"BootFailedOpcode", B->FailedOpcode);
    BtRecordStatus(Ctx, L"BootCommandError", (ULONG)B->CommandError);
    BtRecordStatus(Ctx, L"FwError", (ULONG)B->FwError);
    BtRecordStatus(Ctx, L"HciVersion", B->HciVersion);
    BtRecordStatus(Ctx, L"LmpVersion", B->LmpVersion);
    BtRecordStatus(Ctx, L"Manufacturer", B->Manufacturer);
    /* (HCI revision << 16) | LMP subversion, as bcm4345bt records it. */
    BtRecordStatus(Ctx, L"RomVersion", ((ULONG)B->HciRevision << 16) | B->LmpSubversion);
    BtRecordStatus(Ctx, L"ChipSubver", B->HaveChipSubver ? B->ChipSubver : 0xFFFFFFFF);
    BtRecordStatus(Ctx, L"RtlRomVersion", B->HaveRomVersion ? B->RomVersion : 0xFFFFFFFF);
    BtRecordStatus(Ctx, L"KeyId", B->HaveKeyId ? B->KeyId : 0xFFFFFFFF);
    BtRecordStatus(Ctx, L"DroppedFirmware", B->DroppedFirmware);
    if (B->Ic != NULL) {
        BtRecordString(Ctx, L"ChipName", B->Ic->Name, (ULONG)strlen(B->Ic->Name));
    } else {
        BtRecordString(Ctx, L"ChipName", "unknown", 7);
    }
    BtRecordStatus(Ctx, L"ProjectId", (ULONG)B->Patch.ProjectId);
    BtRecordStatus(Ctx, L"EpatchVersion", B->Patch.FwVersion);
    BtRecordStatus(Ctx, L"PatchChipId", B->Patch.ChipId);
    BtRecordStatus(Ctx, L"PatchLength", B->Patch.PatchLength);
    BtRecordStatus(Ctx, L"DownloadBytes", B->DownloadLength);
    BtRecordStatus(Ctx, L"Fragments", (B->FragmentsSent << 16) | (B->Fragments & 0xFFFF));
    BtRecordStatus(Ctx, L"ConfigBaud", B->Uart.DeviceBaud);
    BtRecordStatus(Ctx, L"FlowControl", B->Uart.FlowControl);
    BtRecordStatus(Ctx, L"BaudReplyLost", B->BaudReplyLost);
    BtRecordStatus(Ctx, L"PatchedVersion", B->PatchedVersionValid ?
                   (((ULONG)B->PatchedHciRevision << 16) | B->PatchedLmpSubversion) : 0);
    BtRecordStatus(Ctx, L"FirmwareLoaded", B->Result == RTK_BOOT_OK);
    BtRecordStatus(Ctx, L"Baud", B->Baud);
    if (B->BdAddrValid) {
        static const UCHAR zero[6] = { 0 };
        BtRecordBinary(Ctx, L"BdAddrFromChip", B->BdAddr, 6);
        BtRecordStatus(Ctx, L"AddressFromChip", RtlCompareMemory(B->BdAddr, zero, 6) != 6);
        BT_LOG("BD_ADDR %02X:%02X:%02X:%02X:%02X:%02X", B->BdAddr[5], B->BdAddr[4], B->BdAddr[3],
               B->BdAddr[2], B->BdAddr[1], B->BdAddr[0]);
    }
    BT_LOG("bring-up: %s (%s); HCI %u rev 0x%04x LMP subver 0x%04x, ROM version %d, key %d, %lu/%lu fragments, patched 0x%04x%04x, %lu baud",
           B->Result == RTK_BOOT_OK ? "patched" : B->Result == RTK_BOOT_ROM_ONLY ? "ROM firmware" : "failed",
           RtkReasonName(B->Reason), B->HciVersion, B->HciRevision, B->LmpSubversion,
           B->HaveRomVersion ? B->RomVersion : -1, B->HaveKeyId ? B->KeyId : -1,
           B->FragmentsSent, B->Fragments, B->PatchedHciRevision, B->PatchedLmpSubversion, B->Baud);
}

NTSTATUS
BtBringUp(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    RTK_BOOT_OPS ops;
    WDFMEMORY fw = NULL, cfg = NULL, dl = NULL;
    ULONG fwLen = 0, cfgLen = 0;
    const u8 *fwData = NULL, *cfgData = NULL;
    u8 *dlData = NULL;
    NTSTATUS status;
    ULONG attempt;
    RTK_BOOT_RESULT_CODE r = RTK_BOOT_FAILED;

    Ctx->Ready = FALSE;
    WdfSpinLockAcquire(Ctx->PacketLock);
    Ctx->BringUp = TRUE;
    WdfSpinLockRelease(Ctx->PacketLock);

    ops.Context = Ctx;
    ops.Command = OpCommand;
    ops.Send = OpSend;
    ops.Delay = OpDelay;
    ops.SetHostBaud = OpSetHostBaud;
    ops.Step = OpStep;

    BtRecordStatus(Ctx, L"FirmwareLoaded", 0);
    if (!Ctx->SkipFirmware) {
        BtCrumb(Ctx, L"BringUp: load firmware");
        if (NT_SUCCESS(LoadFile(Ctx, L"FirmwarePath", BT_DEFAULT_FIRMWARE, BT_FIRMWARE_MAX_BYTES, &fw, &fwLen))) {
            fwData = (const u8 *)WdfMemoryGetBuffer(fw, NULL);
        }
        if (NT_SUCCESS(LoadFile(Ctx, L"ConfigPath", BT_DEFAULT_CONFIG, BT_CONFIG_MAX_BYTES, &cfg, &cfgLen))) {
            cfgData = (const u8 *)WdfMemoryGetBuffer(cfg, NULL);
        }
        BtRecordStatus(Ctx, L"FirmwareFileBytes", fwLen);
        BtRecordStatus(Ctx, L"ConfigFileBytes", cfgLen);
        if (fwData != NULL) {
            WDF_OBJECT_ATTRIBUTES attr;
            WDF_OBJECT_ATTRIBUTES_INIT(&attr);
            attr.ParentObject = Ctx->Device;
            if (NT_SUCCESS(WdfMemoryCreate(&attr, PagedPool, BT_POOL_TAG, fwLen + cfgLen, &dl, (PVOID *)&dlData))) {
                RtlZeroMemory(dlData, fwLen + cfgLen);
            } else {
                dlData = NULL;
            }
        }
    }

    status = STATUS_IO_TIMEOUT;
    for (attempt = 0; attempt < 2; attempt++) {
        BtCrumb(Ctx, attempt == 0 ? L"BringUp: power on, H5 sync" : L"BringUp: power cycle, ROM firmware");
        status = PowerOnAndSync(Ctx);
        if (!NT_SUCCESS(status)) {
            continue;
        }
        /* Second attempt: whatever went wrong half-way, use the ROM. */
        r = RtkBoot(&ops, attempt == 0 ? fwData : NULL, attempt == 0 ? fwLen : 0,
                    cfgData, cfgLen, dlData, dlData != NULL ? fwLen + cfgLen : 0, &Ctx->Boot);
        RecordBoot(Ctx, &Ctx->Boot);
        BtRecordStatus(Ctx, L"BootAttempts", attempt + 1);
        if (r != RTK_BOOT_FAILED) {
            status = STATUS_SUCCESS;
            break;
        }
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    }
    BtRecordStatus(Ctx, L"ResetStatus", (ULONG)status);

    if (fw != NULL) {
        WdfObjectDelete(fw);
    }
    if (cfg != NULL) {
        WdfObjectDelete(cfg);
    }
    if (dl != NULL) {
        WdfObjectDelete(dl);
    }

    WdfSpinLockAcquire(Ctx->PacketLock);
    Ctx->BringUp = FALSE;
    Ctx->Events.Count = 0;
    Ctx->Acl.Count = 0;
    WdfSpinLockRelease(Ctx->PacketLock);
    BtRecordStatus(Ctx, L"BringUpStatus", (ULONG)status);
    if (NT_SUCCESS(status)) {
        Ctx->Ready = TRUE;
    } else {
        WdfSpinLockAcquire(Ctx->PacketLock);
        Ctx->LinkEnabled = FALSE;
        WdfSpinLockRelease(Ctx->PacketLock);
        UartSetBaud(Ctx, BT_INIT_BAUD);
        BtPower(Ctx, FALSE);
    }
    return status;
}

VOID
BtInitQueuesAndFifos(_In_ PBT_DEVICE_CONTEXT Ctx)
{
    FifoInit(&Ctx->Events, Ctx->EventSlots, BT_EVENT_SLOTS);
    FifoInit(&Ctx->Acl, Ctx->AclSlots, BT_ACL_SLOTS);
}
