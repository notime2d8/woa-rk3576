/*++

Copyright (c)  Microsoft Corporation All Rights Reserved

Module Name:

    hw.cpp

Abstract:

    Implementation of Simple Audio Sample HW class. 
    Simple Audio Sample HW has an array for storing mixer and volume settings
    for the topology.
--*/
#include "definitions.h"
#include "hw.h"
#include <ntstrsafe.h>

BOOL I2SInterrupt(PVOID pHW) {
    CCsAudioRk3xHW* hw = (CCsAudioRk3xHW*)pHW;

    return hw->rk3x_irq();
}

//=============================================================================
// CCsAudioRk3xHW
//=============================================================================

//=============================================================================
#pragma code_seg("PAGE")
CCsAudioRk3xHW::CCsAudioRk3xHW(
    _In_ PRKDSP_BUS_INTERFACE     RKdspInterface,
    _In_ WDFDEVICE                wdfDevice
)
: m_ulMux(0),
    m_bDevSpecific(FALSE),
    m_iDevSpecific(0),
    m_uiDevSpecific(0)
/*++

Routine Description:

    Constructor for CsAudioRk3xHW. 

Arguments:

Return Value:

    void

--*/
{
    PAGED_CODE();

#if USERKHW
    TPLG_INFO tplgInfo = { 0 };

    RKdspInterface->GetResources(RKdspInterface->Context, &m_MMIO, &tplgInfo);

    RtlZeroMemory(&this->outputStream, sizeof(this->outputStream));
    RtlZeroMemory(&this->inputStream, sizeof(this->inputStream));
    RtlZeroMemory(&this->outputDiag, sizeof(this->outputDiag));
    RtlZeroMemory(&this->inputDiag, sizeof(this->inputDiag));
    this->initCalls = 0;
    RtlZeroMemory(this->evCount, sizeof(this->evCount));
    RtlZeroMemory(this->evLast, sizeof(this->evLast));
    this->diagPdo = NULL;

    KeInitializeGuardedMutex(&this->jackLock);
    this->jackPortEvents = NULL;
    this->jackPinId = 0;
    this->jackIsConnected = TRUE;
    this->jackReported = FALSE;
    this->jackReports = 0;
    this->jackEvents = 0;

    m_rkdspInterface = *RKdspInterface;
    m_wdfDevice = wdfDevice;

    this->m_rkdspInterface.RegisterInterrupt(this->m_rkdspInterface.Context, &I2SInterrupt, NULL, this);

    if (tplgInfo.rkTplg && tplgInfo.rkTplgSz > offsetof(RK_TPLG, length)) {
        PRK_TPLG rawSofTplg = (PRK_TPLG)tplgInfo.rkTplg;
        if (rawSofTplg->magic == RKTPLG_MAGIC) {
            RtlCopyMemory(&this->rkTPLG, tplgInfo.rkTplg, min(tplgInfo.rkTplgSz, sizeof(RK_TPLG)));
        }
        this->rkTPLG.magic = RKTPLG_MAGIC;
        this->rkTPLG.length = sizeof(RK_TPLG);
    }

    this->isSai = (this->rkTPLG.sai != 0);
    this->isSpdif = (this->rkTPLG.spdif != 0);
    if (this->isSpdif) {
        this->isSai = FALSE;
    }
#endif
    
    MixerReset();
} // CsAudioRk3xHW
#pragma code_seg()

bool CCsAudioRk3xHW::ResourcesValidated() {
    if (!m_MMIO.Base.Base)
        return false;

    if (!NT_SUCCESS(connectDMA()))
        return false;

    this->isJack = (strcmp(this->rkTPLG.audio_tplg, JACK_TPLG) == 0);
    this->isHdmi = (strcmp(this->rkTPLG.audio_tplg, HDMI_TPLG) == 0);
    this->isDp = (strcmp(this->rkTPLG.audio_tplg, DP_TPLG) == 0);

    if (this->isJack) {
        if (!NT_SUCCESS(this->CSAudioAPIInit()))
            return false;
    } else if (this->isHdmi || this->isDp) {
        // HDMI or DisplayPort presence from the display driver.  Without the
        // callback the HDMI endpoint stays plugged, as before: not a reason
        // to fail.  The DisplayPort endpoint is new and starts unplugged: it
        // appears when the display driver says a DisplayPort sink with audio
        // is driven, so it never takes the default output from the speakers
        // with nothing on the USB-C port.
        if (this->isDp) {
            this->jackIsConnected = FALSE;
        }
        (void)this->CSAudioAPIInit();
    }

    return true;
}

CCsAudioRk3xHW::~CCsAudioRk3xHW() {
    this->m_rkdspInterface.UnregisterInterrupt(this->m_rkdspInterface.Context);

    this->CSAudioAPIDeinit();
}

#if USERKHW
static UINT32 read32(PVOID addr) {
    UINT32 ret = READ_REGISTER_ULONG((ULONG *)addr);
    //DbgPrint("Read from %p: 0x%x\n", addr, ret);
    return ret;
}

static void write32(PVOID addr, UINT32 data) {
    WRITE_REGISTER_ULONG((ULONG *)addr, data);
    //DbgPrint("Write to %p: 0x%x\n", addr, data);
}

UINT32 CCsAudioRk3xHW::i2s_read32(UINT32 reg)
{
    return read32(m_MMIO.Base.baseptr + reg);
}

void CCsAudioRk3xHW::i2s_write32(UINT32 reg, UINT32 val)
{
    write32(m_MMIO.Base.baseptr + reg, val);
}

void CCsAudioRk3xHW::i2s_update32(UINT32 reg, UINT32 mask, UINT32 val)
{
    UINT32 tmp = i2s_read32(reg);
    tmp &= ~mask;
    tmp |= val;
    i2s_write32(reg, tmp);
}
#endif

struct rk_stream* CCsAudioRk3xHW::rk_get_stream(eDeviceType deviceType) {
    switch (deviceType) {
    case eOutputDevice:
        return &this->outputStream;
    case eInputDevice:
        return &this->inputStream;
    default:
        return NULL;
    }
}

NTSTATUS CCsAudioRk3xHW::rk3x_init() {
#if USERKHW
    this->initCalls++;

    this->m_rkdspInterface.SetDSPPowerState(this->m_rkdspInterface.Context, PowerDeviceD0);

    if (this->isSpdif) {
        NTSTATUS spdifStatus = spdif_init();
        diag_save();
        return spdifStatus;
    }

    if (this->isSai) {
        NTSTATUS saiStatus = sai_init();
        diag_save();
        return saiStatus;
    }
    
    //write defaults
    i2s_write32(I2S_TXCR, 0x7200000f);
    i2s_write32(I2S_RXCR, 0x01c8000f);
    i2s_write32(I2S_CKR, 0x00001f1f);
    i2s_write32(I2S_DMACR, 0x001f0000);
    i2s_write32(I2S_INTCR, 0x01f00000);
    i2s_write32(I2S_TDM_TXCR, 0x00003eff);
    i2s_write32(I2S_TDM_RXCR, 0x00003eff);
    i2s_write32(I2S_CLKDIV, 0x00000707);

    UINT32 clk_trcm = 0 << I2S_CKR_TRCM_SHIFT;
    i2s_update32(I2S_DMACR, I2S_DMACR_TDL_MASK, I2S_DMACR_TDL(16));
    i2s_update32(I2S_DMACR, I2S_DMACR_RDL_MASK, I2S_DMACR_RDL(16));
    i2s_update32(I2S_CKR, I2S_CKR_TRCM_MASK, clk_trcm);

    //Set fmt
    i2s_update32(I2S_CKR, I2S_CKR_MSS_MASK, I2S_CKR_MSS_MASTER); //cbs cfs
    i2s_update32(I2S_CKR,
        I2S_CKR_CKP_MASK | I2S_CKR_TLP_MASK | I2S_CKR_RLP_MASK,
        I2S_CKR_CKP_NORMAL | I2S_CKR_TLP_NORMAL | I2S_CKR_RLP_NORMAL); //nb nf
    i2s_update32(I2S_TXCR,
        I2S_TXCR_IBM_MASK | I2S_TXCR_TFS_MASK | I2S_TXCR_PBM_MASK,
        I2S_TXCR_IBM_NORMAL); //daifmt i2s
    i2s_update32(I2S_RXCR,
        I2S_RXCR_IBM_MASK | I2S_RXCR_TFS_MASK | I2S_RXCR_PBM_MASK,
        I2S_RXCR_IBM_NORMAL); //daifmt i2s

    //Set bclk (bclk = 4, lrclk = 64, fmt = 0xf)
    i2s_update32(I2S_CLKDIV,
        I2S_CLKDIV_TXM_MASK | I2S_CLKDIV_RXM_MASK,
        I2S_CLKDIV_TXM(4) | I2S_CLKDIV_RXM(4));
    i2s_update32(I2S_CKR,
        I2S_CKR_TSD_MASK | I2S_CKR_RSD_MASK,
        I2S_CKR_TSD(64) | I2S_CKR_RSD(64));

    i2s_update32(I2S_TXCR,
        I2S_TXCR_VDW_MASK | I2S_TXCR_CSR_MASK,
        I2S_TXCR_VDW(16));
    i2s_update32(I2S_RXCR,
        I2S_RXCR_VDW_MASK | I2S_RXCR_CSR_MASK,
        I2S_RXCR_VDW(16));

    //set path
    if (this->rkTPLG.i2s_tx_route) {
        i2s_update32(I2S_TXCR,
            I2S_TXCR_PATH_MASK(0),
            I2S_TXCR_PATH(0, (this->rkTPLG.i2s_tx_route >> 12) & 0xf));
        i2s_update32(I2S_TXCR,
            I2S_TXCR_PATH_MASK(1),
            I2S_TXCR_PATH(1, (this->rkTPLG.i2s_tx_route >> 8) & 0xf));
        i2s_update32(I2S_TXCR,
            I2S_TXCR_PATH_MASK(2),
            I2S_TXCR_PATH(2, (this->rkTPLG.i2s_tx_route >> 4) & 0xf));
        i2s_update32(I2S_TXCR,
            I2S_TXCR_PATH_MASK(3),
            I2S_TXCR_PATH(3, (this->rkTPLG.i2s_tx_route >> 0) & 0xf));
    }

    if (this->rkTPLG.i2s_rx_route) {
        i2s_update32(I2S_RXCR,
            I2S_RXCR_PATH_MASK(0),
            I2S_RXCR_PATH(0, (this->rkTPLG.i2s_rx_route >> 12) & 0xf));
        i2s_update32(I2S_RXCR,
            I2S_RXCR_PATH_MASK(1),
            I2S_RXCR_PATH(1, (this->rkTPLG.i2s_rx_route >> 8) & 0xf));
        i2s_update32(I2S_RXCR,
            I2S_RXCR_PATH_MASK(2),
            I2S_RXCR_PATH(2, (this->rkTPLG.i2s_rx_route >> 4) & 0xf));
        i2s_update32(I2S_RXCR,
            I2S_RXCR_PATH_MASK(3),
            I2S_RXCR_PATH(3, (this->rkTPLG.i2s_rx_route >> 0) & 0xf));
    }

    return STATUS_SUCCESS;
#else
    return STATUS_SUCCESS;
#endif
}

NTSTATUS CCsAudioRk3xHW::rk3x_deinit() {
#if USERKHW
    if (this->isSpdif) {
        spdif_deinit();
    } else if (this->isSai) {
        sai_deinit();
    }

    this->m_rkdspInterface.SetDSPPowerState(this->m_rkdspInterface.Context, PowerDeviceD3);

    return STATUS_SUCCESS;
#else
    return STATUS_SUCCESS;
#endif
}

BOOLEAN CCsAudioRk3xHW::rk3x_irq() {
    if (this->isSpdif) {
        return FALSE;       // no SPDIF interrupt is ever enabled (spdif_init)
    }

    if (this->isSai) {
        return sai_irq();
    }

    UINT32 val = i2s_read32(I2S_INTSR);

    if (val & I2S_INTSR_TXUI_ACT) {
        DbgPrint("TX FIFO Underrun\n");
        i2s_update32(I2S_INTCR,
            I2S_INTCR_TXUIC, I2S_INTCR_TXUIC);
        i2s_update32(I2S_INTCR,
            I2S_INTCR_TXUIE_MASK,
            I2S_INTCR_TXUIE(0));
    }

    if (val & I2S_INTSR_RXOI_ACT) {
        DbgPrint("RX FIFO Overrun\n");
        i2s_update32(I2S_INTCR,
            I2S_INTCR_RXOIC, I2S_INTCR_RXOIC);
        i2s_update32(I2S_INTCR,
            I2S_INTCR_RXOIE_MASK,
            I2S_INTCR_RXOIE(0));
    }

    return TRUE;
}

NTSTATUS CCsAudioRk3xHW::rk3x_program_dma(eDeviceType deviceType, PMDL mdl, IPortWaveRTStream *stream, UINT32 byteCount) {
#if USERKHW
    struct rk_stream *i2sStream = rk_get_stream(deviceType);
    if (!i2sStream) {
        return STATUS_INVALID_PARAMETER;
    }

    struct rk_diag* diag = (deviceType == eInputDevice) ? &this->inputDiag : &this->outputDiag;
    diag->programCalls++;

    NTSTATUS status = rk3x_program_dma_inner(deviceType, mdl, stream, byteCount, diag);
    diag->programStatus = (ULONG)status;
    diag_save();
    return status;
#else
    return STATUS_SUCCESS;
#endif
}

NTSTATUS CCsAudioRk3xHW::rk3x_program_dma_inner(eDeviceType deviceType, PMDL mdl, IPortWaveRTStream *stream, UINT32 byteCount, struct rk_diag* diag) {
#if USERKHW
    struct rk_stream *i2sStream = rk_get_stream(deviceType);
    if (!i2sStream) {
        return STATUS_INVALID_PARAMETER;
    }

    if (i2sStream->dmaThread) {
        return STATUS_SUCCESS; //already allocated. Return
    }

    int pageCount = stream->GetPhysicalPagesCount(mdl);
    if (pageCount < 1) {
        return STATUS_NO_MEMORY;
    }

    int dmaIndex = 0;
    UINT32 deviceReg = 0;
    switch (deviceType) {
    case eOutputDevice:
        dmaIndex = this->rkTPLG.tx;
        i2sStream->recording = FALSE;
        deviceReg = this->isSpdif ? SPDIF_SMPDR : (this->isSai ? SAI_TXDR : I2S_TXDR);
        break;
    case eInputDevice:
        if (this->isSpdif || (this->isSai && !this->isJack)) {
            return STATUS_NOT_SUPPORTED;    // the HDMI topology has no capture
        }
        dmaIndex = this->rkTPLG.rx;
        i2sStream->recording = TRUE;
        deviceReg = this->isSai ? SAI_RXDR : I2S_RXDR;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    PVOID dmaContext = this->m_DMAInterface.InterfaceHeader.Context;

    i2sStream->bufferBaseAddress = stream->GetPhysicalPageAddress(mdl, 0);
    i2sStream->bufferBytes = byteCount;
    i2sStream->dmaThread = this->m_DMAInterface.GetChannel(dmaContext, dmaIndex);

    diag->bufferPhysHigh = (ULONG)i2sStream->bufferBaseAddress.HighPart;
    diag->bufferPhysLow = i2sStream->bufferBaseAddress.LowPart;
    diag->bufferBytes = byteCount;

    if (!i2sStream->dmaThread) {
        diag->getChannelNull++;
        return STATUS_UNSUCCESSFUL;
    }

    if (i2sStream->bufferBaseAddress.HighPart != 0) {
        // The PL330 programs are 32-bit; the buffer must be below 4 GB.
        DbgPrint("csaudiork3x: DMA buffer above 4 GB\n");
    }

    UINT32 srcAddr;
    UINT32 dstAddr;
    if (i2sStream->recording) {
        srcAddr = this->m_MMIO.PhysAddr.LowPart + deviceReg;
        dstAddr = i2sStream->bufferBaseAddress.LowPart;
    } else {
        srcAddr = i2sStream->bufferBaseAddress.LowPart;
        dstAddr = this->m_MMIO.PhysAddr.LowPart + deviceReg;
    }

    NTSTATUS submitStatus;
    if (!i2sStream->recording) {
        submitStatus = this->m_DMAInterface.SubmitAudioDMA(
            dmaContext,
            i2sStream->dmaThread,
            i2sStream->recording,
            i2sStream->bufferBaseAddress.LowPart,
            this->m_MMIO.PhysAddr.LowPart + deviceReg,
            byteCount,
            byteCount / 2
        );
    }
    else {
        submitStatus = this->m_DMAInterface.SubmitAudioDMA(
            dmaContext,
            i2sStream->dmaThread,
            i2sStream->recording,
            this->m_MMIO.PhysAddr.LowPart + deviceReg,
            i2sStream->bufferBaseAddress.LowPart,
            byteCount,
            byteCount / 2
        );
    }
    diag->submitStatus = (ULONG)submitStatus;
    return submitStatus;
#else
    return STATUS_SUCCESS;
#endif
}

NTSTATUS CCsAudioRk3xHW::rk3x_play(eDeviceType deviceType) {
#if USERKHW
    struct rk_stream* i2sStream = rk_get_stream(deviceType);
    if (!i2sStream) {
        return STATUS_INVALID_PARAMETER;
    }

    struct rk_diag* diag = (deviceType == eInputDevice) ? &this->inputDiag : &this->outputDiag;
    diag->playCalls++;

    if (!i2sStream->dmaThread) {
        diag->playNoThread++;
        diag_save();
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (i2sStream->isActive) {
        diag->playAlreadyActive++;
        diag_save();
        return STATUS_SUCCESS;
    }
    diag->playStarted++;

    switch (deviceType) {
    case eOutputDevice:
        if (this->isSpdif) {
            spdif_play();
            break;
        }
        if (this->isSai) {
            sai_play(eOutputDevice);
            break;
        }
        i2s_update32(I2S_DMACR, I2S_DMACR_TDE_MASK, I2S_DMACR_TDE(1));
        i2s_update32(I2S_XFER, I2S_XFER_TXS_MASK, I2S_XFER_TXS_START);
        break;
    case eInputDevice:
        if (this->isSai) {
            sai_play(eInputDevice);
            break;
        }
        i2s_update32(I2S_DMACR, I2S_DMACR_RDE_MASK, I2S_DMACR_RDE(1));
        i2s_update32(I2S_XFER, I2S_XFER_RXS_MASK, I2S_XFER_RXS_START);
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }
#endif

    i2sStream->isActive = TRUE;
#if USERKHW
    diag_save();
#endif

    if (this->isJack) {
        CsAudioArg arg;
        RtlZeroMemory(&arg, sizeof(CsAudioArg));
        arg.argSz = sizeof(CsAudioArg);
        arg.endpointType = GetCSAudioEndpoint(deviceType);
        arg.endpointRequest = CSAudioEndpointStart;
        ExNotifyCallback(this->CSAudioAPICallback, &arg, &CsAudioArg2);
    }
    return STATUS_SUCCESS;
}

NTSTATUS CCsAudioRk3xHW::rk3x_stop(eDeviceType deviceType) {
#if USERKHW
    struct rk_stream* i2sStream = rk_get_stream(deviceType);
    if (!i2sStream) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!i2sStream->isActive) {
        return STATUS_SUCCESS;
    }

    struct rk_diag* diag = (deviceType == eInputDevice) ? &this->inputDiag : &this->outputDiag;
    diag->stopCalls++;

    if (!i2sStream->dmaThread) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (this->isJack) {
        CsAudioArg arg;
        RtlZeroMemory(&arg, sizeof(CsAudioArg));
        arg.argSz = sizeof(CsAudioArg);
        arg.endpointType = GetCSAudioEndpoint(deviceType);
        arg.endpointRequest = CSAudioEndpointStop;
        ExNotifyCallback(this->CSAudioAPICallback, &arg, &CsAudioArg2);
    }

    switch (deviceType) {
    case eOutputDevice:
        if (this->isSpdif) {
            spdif_stop();
            break;
        }
        if (this->isSai) {
            sai_stop(eOutputDevice);
            break;
        }
        i2s_update32(I2S_DMACR, I2S_DMACR_TDE_MASK, I2S_DMACR_TDE(0));
        i2s_update32(I2S_XFER, I2S_XFER_TXS_MASK, I2S_XFER_TXS_STOP);
        break;
    case eInputDevice:
        if (this->isSai) {
            sai_stop(eInputDevice);
            break;
        }
        i2s_update32(I2S_DMACR, I2S_DMACR_RDE_MASK, I2S_DMACR_RDE(0));
        i2s_update32(I2S_XFER, I2S_XFER_RXS_MASK, I2S_XFER_RXS_STOP);
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    PVOID dmaContext = m_DMAInterface.InterfaceHeader.Context;
    HANDLE dmaThread = i2sStream->dmaThread;

    this->m_DMAInterface.StopDMA(dmaContext, dmaThread);
    if (!this->m_DMAInterface.FreeChannel(dmaContext, dmaThread)) {
        diag->freeChannelFail++;
    }

    if (this->isSai || this->isSpdif) {
        // sai_stop() and spdif_stop() already cleared the TX or RX logic.
        i2sStream->dmaThread = NULL;
        i2sStream->bufferBytes = 0;
        i2sStream->isActive = FALSE;
        return STATUS_SUCCESS;
    }

    UINT32 clr = 0;

    switch (deviceType) {
    case eOutputDevice:
        clr = I2S_CLR_TXC;
        break;
    case eInputDevice:
        clr = I2S_CLR_RXC;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    i2s_update32(I2S_CLR, clr, clr);

    for (int i = 0; i < 10; i++) {
        UINT32 reg = i2s_read32(I2S_CLR);
        if ((reg & clr) == 0){
            break;
        }
        LARGE_INTEGER Interval;
        Interval.QuadPart = -100;
        KeDelayExecutionThread(KernelMode, FALSE, &Interval);
    }

    i2s_update32(I2S_CLR, clr, 0);

    i2sStream->dmaThread = NULL;
    i2sStream->bufferBytes = 0;
    i2sStream->isActive = FALSE;
#endif
    return STATUS_SUCCESS;
}

#if USERKHW
//=============================================================================
// SAI (RK3576)
//
// RK3576 audio is the SAI block, not the I2S/TDM block the code above
// programs.  The register model is different (see sai.h), and so is the
// sequence, which follows mainline Linux sound/soc/rockchip/rockchip_sai.c:
// set_fmt, hw_params and prepare in sai_init, trigger start and stop in
// sai_play and sai_stop.
//
// Two uses, both with the SAI as I2S bit-clock and frame-sync master,
// 2 channels in 32-bit slots on lane 0, 48 kHz, one 32-bit FIFO word per
// sample (24 valid bits in a 32-bit container):
//
//   "hdmi"      SAI6 into the HDMI controller.  TX only.
//   "i2s-jack"  a codec on the SAI's pins (TaishanPi 3M: ES8388 on SAI1).
//               TX and RX, the codec slave on the same sclk and LRCK.
//
// The firmware sets mclk and, for HDMI, the HDMI controller's audio path at
// boot (edk2-rk3576 DwHdmiQpAudio.c and the board's audio preset) and tells
// us the mclk as "rockchip,mclk-fs".  Nothing here touches the CRU or the
// HDMI controller.  Which SDO and SDI carry lane 0 comes from
// "rockchip,sai-tx-route" and "rockchip,sai-rx-route", packed the way the
// RK3588 I2S routes are (one nibble per lane, lane 0 in bits 15:12).
//=============================================================================

#define SAI_SLOT_BITS       32
#define SAI_SLOTS           2
#define SAI_FRAME_BITS      (SAI_SLOT_BITS * SAI_SLOTS)    // sclk per frame
#define SAI_TX_DMA_LEVEL    16                              // half the 32-entry FIFO
#define SAI_RX_DMA_LEVEL    8                               // one PL330 burst (8 words)

BOOLEAN CCsAudioRk3xHW::sai_poll(UINT32 reg, UINT32 mask, UINT32 want) {
    for (int i = 0; i < 100; i++) {
        if ((i2s_read32(reg) & mask) == want) {
            return TRUE;
        }
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

void CCsAudioRk3xHW::sai_set_paths() {
    UINT32 val = i2s_read32(SAI_PATH_SEL);

    // Lane n of rockchip,sai-tx-route = rockchip's sdo[n]: SDO n sends
    // path sdo[n] (rockchip_sai_path_config), as mainline does.
    if (this->rkTPLG.i2s_tx_route) {
        val &= ~SAI_PATH_SEL_TX_MASK;
        for (UINT32 n = 0; n < 4; n++) {
            UINT32 path = (this->rkTPLG.i2s_tx_route >> (12 - n * 4)) & 0x3;
            val |= SAI_PATH_SEL_TX(n, path);
        }
    }

    if (this->rkTPLG.i2s_rx_route) {
        val &= ~SAI_PATH_SEL_RX_MASK;
        for (UINT32 n = 0; n < 4; n++) {
            UINT32 sdi = (this->rkTPLG.i2s_rx_route >> (12 - n * 4)) & 0x3;
            val |= SAI_PATH_SEL_RX(n, sdi);
        }
    }

    i2s_write32(SAI_PATH_SEL, val);
}

NTSTATUS CCsAudioRk3xHW::sai_init() {
    UINT32 mclkFs = this->rkTPLG.mclk_fs ? this->rkTPLG.mclk_fs : 256;
    UINT32 xcr;

    if (mclkFs < SAI_FRAME_BITS || (mclkFs % SAI_FRAME_BITS) != 0) {
        DbgPrint("csaudiork3x: SAI mclk-fs %u is not a multiple of %u\n", mclkFs, SAI_FRAME_BITS);
        return STATUS_INVALID_PARAMETER;
    }

    DbgPrint("csaudiork3x: SAI version 0x%08x, mclk-fs %u, sclk = mclk / %u, %s\n",
        i2s_read32(SAI_VERSION), mclkFs, mclkFs / SAI_FRAME_BITS,
        this->isJack ? "codec, TX and RX" : "TX only");

    // Format and clock registers can only be written with XFER.CLK clear.
    i2s_write32(SAI_XFER, 0);
    if (!sai_poll(SAI_STATUS, SAI_STATUS_FS_IDLE, SAI_STATUS_FS_IDLE)) {
        DbgPrint("csaudiork3x: SAI frame sync did not go idle\n");
    }

    i2s_write32(SAI_DMACR, 0);
    i2s_write32(SAI_INTCR, SAI_INTCR_TXUIC | SAI_INTCR_RXOIC);

    i2s_write32(SAI_CLR, SAI_CLR_TXC | SAI_CLR_RXC);
    if (!sai_poll(SAI_CLR, SAI_CLR_TXC | SAI_CLR_RXC, 0)) {
        DbgPrint("csaudiork3x: SAI TX/RX clear did not complete\n");
    }

    // Master, normal sclk and frame sync polarity, sclk = 64 fs.
    i2s_write32(SAI_CKR, SAI_CKR_MDIV(mclkFs / SAI_FRAME_BITS));

    // I2S: data left justified in the slot, one sclk after the FS edge.
    // RXCR has the same layout as TXCR.
    xcr = SAI_XCR_EDGE_SHIFT_1 |
          SAI_XCR_CSR(1) |
          SAI_XCR_SNB(SAI_SLOTS) |
          SAI_XCR_VDJ_L |
          SAI_XCR_SBW(SAI_SLOT_BITS) |
          SAI_XCR_VDW(32);
    i2s_write32(SAI_TXCR, xcr);
    i2s_write32(SAI_TX_SHIFT, SAI_XSHIFT_RIGHT(2));
    if (this->isJack) {
        i2s_write32(SAI_RXCR, xcr);
        i2s_write32(SAI_RX_SHIFT, SAI_XSHIFT_RIGHT(2));
    }

    // LRCK: 64 sclk per frame, high and low for half of it each.
    i2s_write32(SAI_FSCR,
        SAI_FSCR_EDGE_DUAL |
        SAI_FSCR_FPW(SAI_FRAME_BITS / 2) |
        SAI_FSCR_FW(SAI_FRAME_BITS));

    i2s_write32(SAI_MONO_CR, 0);
    sai_set_paths();

    i2s_write32(SAI_DMACR, SAI_DMACR_TDL(SAI_TX_DMA_LEVEL) |
        (this->isJack ? SAI_DMACR_RDL(SAI_RX_DMA_LEVEL) : 0));

    // Keep sclk and LRCK running from here on, also between streams: the
    // HDMI controller always has an I2S clock, and the codec, the I2S slave,
    // keeps its DAC and ADC clocked.  With TXS and RXS clear the SAI sends
    // nothing (the sink and the codec hear silence) and ignores its input.
    KeStallExecutionProcessor(20);
    i2s_write32(SAI_XFER, SAI_XFER_CLK | SAI_XFER_FSS);

    return STATUS_SUCCESS;
}

void CCsAudioRk3xHW::sai_deinit() {
    i2s_write32(SAI_DMACR, SAI_DMACR_TDL(SAI_TX_DMA_LEVEL));
    i2s_write32(SAI_XFER, 0);
    sai_poll(SAI_STATUS, SAI_STATUS_FS_IDLE, SAI_STATUS_FS_IDLE);
}

void CCsAudioRk3xHW::sai_play(eDeviceType deviceType) {
    if (deviceType == eInputDevice) {
        // Overrun reporting on, then DMA, then receive.
        i2s_update32(SAI_INTCR, SAI_INTCR_RXOIC | SAI_INTCR_TXUIC, SAI_INTCR_RXOIC);
        i2s_update32(SAI_INTCR, SAI_INTCR_RXOIE | SAI_INTCR_TXUIC, SAI_INTCR_RXOIE);
        i2s_update32(SAI_DMACR, SAI_DMACR_RDE, SAI_DMACR_RDE);
        i2s_update32(SAI_XFER,
            SAI_XFER_CLK | SAI_XFER_FSS | SAI_XFER_RXS,
            SAI_XFER_CLK | SAI_XFER_FSS | SAI_XFER_RXS);
        return;
    }

    // Underrun reporting on, then DMA, then transmit.  INTCR's clear bits are
    // write-one, so the masks keep the other direction's clear bit at 0.
    i2s_update32(SAI_INTCR, SAI_INTCR_TXUIC | SAI_INTCR_RXOIC, SAI_INTCR_TXUIC);
    i2s_update32(SAI_INTCR, SAI_INTCR_TXUIE | SAI_INTCR_RXOIC, SAI_INTCR_TXUIE);
    i2s_update32(SAI_DMACR, SAI_DMACR_TDE, SAI_DMACR_TDE);
    i2s_update32(SAI_XFER,
        SAI_XFER_CLK | SAI_XFER_FSS | SAI_XFER_TXS,
        SAI_XFER_CLK | SAI_XFER_FSS | SAI_XFER_TXS);
}

void CCsAudioRk3xHW::sai_stop(eDeviceType deviceType) {
    if (deviceType == eInputDevice) {
        i2s_update32(SAI_INTCR, SAI_INTCR_RXOIE | SAI_INTCR_RXOIC | SAI_INTCR_TXUIC, SAI_INTCR_RXOIC);
        i2s_update32(SAI_DMACR, SAI_DMACR_RDE, 0);
        i2s_update32(SAI_XFER, SAI_XFER_RXS, 0);
        if (!sai_poll(SAI_STATUS, SAI_STATUS_RX_IDLE, SAI_STATUS_RX_IDLE)) {
            DbgPrint("csaudiork3x: SAI RX did not go idle\n");
        }

        i2s_update32(SAI_CLR, SAI_CLR_RXC | SAI_CLR_TXC, SAI_CLR_RXC);
        if (!sai_poll(SAI_CLR, SAI_CLR_RXC, 0)) {
            DbgPrint("csaudiork3x: SAI RX clear did not complete\n");
        }
        return;
    }

    i2s_update32(SAI_INTCR, SAI_INTCR_TXUIE | SAI_INTCR_TXUIC | SAI_INTCR_RXOIC, SAI_INTCR_TXUIC);
    i2s_update32(SAI_DMACR, SAI_DMACR_TDE, 0);
    i2s_update32(SAI_XFER, SAI_XFER_TXS, 0);
    if (!sai_poll(SAI_STATUS, SAI_STATUS_TX_IDLE, SAI_STATUS_TX_IDLE)) {
        DbgPrint("csaudiork3x: SAI TX did not go idle\n");
    }

    i2s_update32(SAI_CLR, SAI_CLR_TXC | SAI_CLR_RXC, SAI_CLR_TXC);
    if (!sai_poll(SAI_CLR, SAI_CLR_TXC, 0)) {
        DbgPrint("csaudiork3x: SAI TX clear did not complete\n");
    }
}

BOOLEAN CCsAudioRk3xHW::sai_irq() {
    UINT32 val = i2s_read32(SAI_INTSR);
    BOOLEAN handled = FALSE;

    if (val & SAI_INTSR_TXUI_ACT) {
        DbgPrint("csaudiork3x: SAI TX FIFO underrun\n");
        i2s_update32(SAI_INTCR, SAI_INTCR_TXUIE | SAI_INTCR_TXUIC | SAI_INTCR_RXOIC, SAI_INTCR_TXUIC);
        handled = TRUE;
    }

    if (val & SAI_INTSR_RXOI_ACT) {
        DbgPrint("csaudiork3x: SAI RX FIFO overrun\n");
        i2s_update32(SAI_INTCR, SAI_INTCR_RXOIE | SAI_INTCR_RXOIC | SAI_INTCR_TXUIC, SAI_INTCR_RXOIC);
        handled = TRUE;
    }

    return handled;
}
#endif

#if USERKHW
//=============================================================================
// SPDIF transmitter (RK3576 spdif_tx3)
//
// DisplayPort audio on the RK3576 is not an I2S link: the SoC's spdif_tx3
// feeds the DisplayPort controller's SPDIF input inside the chip (vendor
// rk3576.dtsi spdif_tx3 and the board's dp0_sound: cpu = spdif_tx3, codec =
// dp0).  The sequence is the vendor kernel's sound/soc/rockchip/
// rockchip_spdif.c: hw_params in spdif_init, trigger start and stop in
// spdif_play and spdif_stop.  One fixed stream, the "dp" topology's: 48 kHz,
// 2 channels, one 32-bit FIFO word per sample with the sample in its upper
// 24 bits (what Linux sets for S32_LE), the same Windows format as the
// "hdmi" topology.
//
// The firmware sets mclk_spdif_tx3 and ungates the block's clocks (edk2-rk3576
// DwHdmiQpAudio.c, PcdDpAudioPreset) and gives the mclk as "rockchip,mclk-fs";
// the block is in PD_VO1, which the firmware powers for DisplayPort Alt Mode
// (the ACPI device is only there when all of that holds).  The display driver
// sets the DisplayPort controller's audio input and packets up.  Nothing here
// touches the CRU or the controller.
//=============================================================================

#define SPDIF_RATE_HZ       48000u
#define SPDIF_BMC_FS        128u        // biphase mark clock = 128 fs
#define SPDIF_TX_DMA_LEVEL  16u         // as Linux; the PL330 bursts are 8 words

//
// IEC 60958 consumer channel status for 48 kHz and a 24-bit sample, as
// snd_pcm_create_iec958_consumer_hw_params() fills it:
//   CS0 0x04 not copyright, CS1 0x00 general, CS2 0x00,
//   CS3 0x02 48 kHz, CS4 0x0B 24-bit, CS5 0x00.
// CHNSRn holds bytes 2n and 2n+1, once for each subframe (CS_FRAME).
//
#define SPDIF_CS_FRAME(lo, hi)  ((((UINT32)(hi) << 8) | (lo)) * 0x00010001u)
#define SPDIF_CHNSR0_VALUE      SPDIF_CS_FRAME(0x04, 0x00)
#define SPDIF_CHNSR1_VALUE      SPDIF_CS_FRAME(0x00, 0x02)
#define SPDIF_CHNSR2_VALUE      SPDIF_CS_FRAME(0x0B, 0x00)

NTSTATUS CCsAudioRk3xHW::spdif_init() {
    UINT32 mclkFs = this->rkTPLG.mclk_fs ? this->rkTPLG.mclk_fs : 256;

    if (mclkFs < SPDIF_BMC_FS || (mclkFs % SPDIF_BMC_FS) != 0 || (mclkFs / SPDIF_BMC_FS) > 256) {
        DbgPrint("csaudiork3x: SPDIF mclk-fs %u is not a multiple of %u\n", mclkFs, SPDIF_BMC_FS);
        return STATUS_INVALID_PARAMETER;
    }

    DbgPrint("csaudiork3x: SPDIF TX, mclk-fs %u, bit clock = mclk / %u\n", mclkFs, mclkFs / SPDIF_BMC_FS);

    // Stopped, no DMA request, no interrupt.
    i2s_update32(SPDIF_XFER, SPDIF_XFER_TXS, 0);
    i2s_write32(SPDIF_DMACR, SPDIF_DMACR_TDL(SPDIF_TX_DMA_LEVEL));
    i2s_write32(SPDIF_INTCR, 0);

    // L-PCM: every sample valid (validity bits 0), the channel status above.
    for (UINT32 i = 0; i < 12; i++) {
        i2s_write32(SPDIF_VLDFR(i), 0);
    }
    i2s_update32(SPDIF_CFGR, SPDIF_CFGR_VFE, 0);
    i2s_write32(SPDIF_CHNSR(0), SPDIF_CHNSR0_VALUE);
    i2s_write32(SPDIF_CHNSR(1), SPDIF_CHNSR1_VALUE);
    i2s_write32(SPDIF_CHNSR(2), SPDIF_CHNSR2_VALUE);
    i2s_update32(SPDIF_CFGR, SPDIF_CFGR_CSE, SPDIF_CFGR_CSE);

    // Clear the transmit logic, then the clock divider and the sample layout.
    i2s_update32(SPDIF_CFGR, SPDIF_CFGR_CLR, SPDIF_CFGR_CLR);
    KeStallExecutionProcessor(1);
    i2s_update32(SPDIF_CFGR,
        SPDIF_CFGR_CLK_DIV_MASK | SPDIF_CFGR_HALFWORD | SPDIF_CFGR_VDW_MASK | SPDIF_CFGR_ADJ_LEFT,
        SPDIF_CFGR_CLK_DIV(mclkFs / SPDIF_BMC_FS) | SPDIF_CFGR_HALFWORD | SPDIF_CFGR_VDW_24 | SPDIF_CFGR_ADJ_LEFT);

    return STATUS_SUCCESS;
}

void CCsAudioRk3xHW::spdif_deinit() {
    i2s_update32(SPDIF_DMACR, SPDIF_DMACR_TDE, 0);
    i2s_update32(SPDIF_XFER, SPDIF_XFER_TXS, 0);
}

void CCsAudioRk3xHW::spdif_play() {
    // DMA request, then transmit (rk_spdif_trigger).
    i2s_update32(SPDIF_DMACR, SPDIF_DMACR_TDE | SPDIF_DMACR_TDL_MASK,
        SPDIF_DMACR_TDE | SPDIF_DMACR_TDL(SPDIF_TX_DMA_LEVEL));
    i2s_update32(SPDIF_XFER, SPDIF_XFER_TXS, SPDIF_XFER_TXS);
}

void CCsAudioRk3xHW::spdif_stop() {
    i2s_update32(SPDIF_DMACR, SPDIF_DMACR_TDE, 0);
    i2s_update32(SPDIF_XFER, SPDIF_XFER_TXS, 0);

    // Drop what is left in the FIFO, so the next stream starts on a frame
    // boundary (Linux does this in the next hw_params).
    i2s_update32(SPDIF_CFGR, SPDIF_CFGR_CLR, SPDIF_CFGR_CLR);
    KeStallExecutionProcessor(1);
}
#endif

#if USERKHW
//
// Diagnostics: the counters above, into this audio device's Device
// Parameters key (HKLM\SYSTEM\CurrentControlSet\Enum\CSAUDIO\RK&CLTR\<n>).
// Only at PASSIVE_LEVEL; the STOP path runs under a spin lock and skips it.
//
//
// Not WdfDeviceOpenRegistryKey: m_wdfDevice is a WDF *miniport* device,
// created without a PDO (CAdapterCommon::Init), and the framework has no
// device key to open for it.  The 1.0.0.83 build did that and the board
// bugchecked as soon as the audio device started.  The PDO comes from
// PcGetPhysicalDeviceObject instead.
//
static void diag_put(HANDLE key, PCWSTR name, ULONG value) {
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, name);
    ZwSetValueKey(key, &us, 0, REG_DWORD, &value, sizeof(value));
}

void CCsAudioRk3xHW::diag_save() {
    HANDLE key = NULL;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || this->diagPdo == NULL) {
        return;
    }
    if (!NT_SUCCESS(IoOpenDeviceRegistryKey(this->diagPdo, PLUGPLAY_REGKEY_DEVICE,
            KEY_WRITE, &key))) {
        return;
    }

    diag_put(key, L"DiagMmio", this->m_MMIO.PhysAddr.LowPart);
    diag_put(key, L"DiagIsSai", this->isSai);
    diag_put(key, L"DiagIsJack", this->isJack);
    diag_put(key, L"DiagIsSpdif", this->isSpdif);
    diag_put(key, L"DiagInitCalls", this->initCalls);
    diag_put(key, L"DiagTxRoute", this->rkTPLG.i2s_tx_route);
    diag_put(key, L"DiagDmaTx", this->rkTPLG.tx);

    static const PCWSTR names[2][13] = {
        { L"OutProgramCalls", L"OutProgramStatus", L"OutGetChannelNull", L"OutSubmitStatus",
          L"OutBufPhysHigh", L"OutBufPhysLow", L"OutBufBytes", L"OutPlayCalls",
          L"OutPlayNoThread", L"OutPlayAlreadyActive", L"OutPlayStarted", L"OutStopCalls",
          L"OutFreeChannelFail" },
        { L"InProgramCalls", L"InProgramStatus", L"InGetChannelNull", L"InSubmitStatus",
          L"InBufPhysHigh", L"InBufPhysLow", L"InBufBytes", L"InPlayCalls",
          L"InPlayNoThread", L"InPlayAlreadyActive", L"InPlayStarted", L"InStopCalls",
          L"InFreeChannelFail" },
    };
    const struct rk_diag* d[2] = { &this->outputDiag, &this->inputDiag };
    for (int i = 0; i < 2; i++) {
        const ULONG* v = (const ULONG*)d[i];
        for (int j = 0; j < 13; j++) {
            diag_put(key, names[i][j], v[j]);
        }
    }

    static const PCWSTR evNames[DIAG_EV_COUNT] = {
        L"DataRange", L"NewStreamEnter", L"NewStreamFormat", L"NewStreamRate",
        L"NewStreamStatus", L"IsFormat", L"Proposed", L"AllocSize", L"AllocStatus",
        L"SetState", L"SetStateStatus", L"GetPosition", L"StreamClosed",
        L"NewStreamTag", L"NewStreamMask", L"NewStreamSub", L"ProposedFormat", L"ProposedSub",
        L"DrClient", L"DrPath",
    };
    for (int dir = 0; dir < 2; dir++) {
        for (int e = 0; e < DIAG_EV_COUNT; e++) {
            WCHAR name[48];
            RtlStringCchPrintfW(name, ARRAYSIZE(name), L"Ev%s%sCount", dir ? L"In" : L"Out", evNames[e]);
            diag_put(key, name, this->evCount[dir][e]);
            RtlStringCchPrintfW(name, ARRAYSIZE(name), L"Ev%s%sLast", dir ? L"In" : L"Out", evNames[e]);
            diag_put(key, name, this->evLast[dir][e]);
        }
    }

    if (this->isSpdif) {
        // SPDIF registers as this driver sees them.  SDBLR is the number of
        // words in the transmit FIFO: it moves while a stream plays.
        diag_put(key, L"SpdifCfgr", i2s_read32(SPDIF_CFGR));
        diag_put(key, L"SpdifDmacr", i2s_read32(SPDIF_DMACR));
        diag_put(key, L"SpdifXfer", i2s_read32(SPDIF_XFER));
        diag_put(key, L"SpdifSdblr", i2s_read32(SPDIF_SDBLR));
        diag_put(key, L"SpdifChnsr0", i2s_read32(SPDIF_CHNSR(0)));
        diag_put(key, L"SpdifChnsr1", i2s_read32(SPDIF_CHNSR(1)));
        ZwClose(key);
        return;
    }

    // SAI registers as this driver sees them.
    diag_put(key, L"SaiXfer", i2s_read32(this->isSai ? SAI_XFER : I2S_XFER));
    diag_put(key, L"SaiDmacr", i2s_read32(this->isSai ? SAI_DMACR : I2S_DMACR));

    ZwClose(key);
}
#endif

#if USERKHW
void CCsAudioRk3xHW::diag_event(BOOLEAN capture, ULONG id, ULONG value) {
    if (id >= DIAG_EV_COUNT) {
        return;
    }
    int dir = capture ? 1 : 0;
    this->evCount[dir][id]++;
    this->evLast[dir][id] = value;
    if (id != DIAG_EV_GETPOSITION) {
        diag_save();        // written at once; skipped above PASSIVE_LEVEL
    }
}
#endif

NTSTATUS CCsAudioRk3xHW::rk3x_current_position(eDeviceType deviceType, UINT32 *linkPos, UINT64 *linearPos) {
#if USERKHW
    struct rk_stream* i2sStream = rk_get_stream(deviceType);
    if (!i2sStream) {
        return STATUS_INVALID_PARAMETER;
    }

    if (!i2sStream->isActive) {
        return STATUS_SUCCESS;
    }

    if (!i2sStream->dmaThread) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    PVOID dmaContext = this->m_DMAInterface.InterfaceHeader.Context;
    UINT32 sourceAddr;
    UINT32 dstAddr;

    this->m_DMAInterface.GetThreadRegisters(
        dmaContext,
        i2sStream->dmaThread,
        NULL,
        &sourceAddr,
        &dstAddr
    );

    UINT32 positionOffset;
    if (i2sStream->recording) {
        positionOffset = dstAddr - i2sStream->bufferBaseAddress.LowPart;
    }
    else {
        positionOffset = sourceAddr - i2sStream->bufferBaseAddress.LowPart;
    }

    if (linkPos)
        *linkPos = positionOffset;
    if (linearPos)
        *linearPos = positionOffset;
#endif
    return STATUS_SUCCESS;
}

//=============================================================================
BOOL
CCsAudioRk3xHW::bGetDevSpecific()
/*++

Routine Description:

  Gets the HW (!) Device Specific info

Arguments:

  N/A

Return Value:

  True or False (in this example).

--*/
{
    return m_bDevSpecific;
} // bGetDevSpecific

//=============================================================================
void
CCsAudioRk3xHW::bSetDevSpecific
(
    _In_  BOOL                bDevSpecific
)
/*++

Routine Description:

  Sets the HW (!) Device Specific info

Arguments:

  fDevSpecific - true or false for this example.

Return Value:

    void

--*/
{
    m_bDevSpecific = bDevSpecific;
} // bSetDevSpecific

//=============================================================================
INT
CCsAudioRk3xHW::iGetDevSpecific()
/*++

Routine Description:

  Gets the HW (!) Device Specific info

Arguments:

  N/A

Return Value:

  int (in this example).

--*/
{
    return m_iDevSpecific;
} // iGetDevSpecific

//=============================================================================
void
CCsAudioRk3xHW::iSetDevSpecific
(
    _In_  INT                 iDevSpecific
)
/*++

Routine Description:

  Sets the HW (!) Device Specific info

Arguments:

  fDevSpecific - true or false for this example.

Return Value:

    void

--*/
{
    m_iDevSpecific = iDevSpecific;
} // iSetDevSpecific

//=============================================================================
UINT
CCsAudioRk3xHW::uiGetDevSpecific()
/*++

Routine Description:

  Gets the HW (!) Device Specific info

Arguments:

  N/A

Return Value:

  UINT (in this example).

--*/
{
    return m_uiDevSpecific;
} // uiGetDevSpecific

//=============================================================================
void
CCsAudioRk3xHW::uiSetDevSpecific
(
    _In_  UINT                uiDevSpecific
)
/*++

Routine Description:

  Sets the HW (!) Device Specific info

Arguments:

  uiDevSpecific - int for this example.

Return Value:

    void

--*/
{
    m_uiDevSpecific = uiDevSpecific;
} // uiSetDevSpecific

//=============================================================================
ULONG                       
CCsAudioRk3xHW::GetMixerMux()
/*++

Routine Description:

  Return the current mux selection

Arguments:

Return Value:

  ULONG

--*/
{
    return m_ulMux;
} // GetMixerMux

//=============================================================================
LONG
CCsAudioRk3xHW::GetMixerPeakMeter
(   
    _In_  ULONG                   ulNode,
    _In_  ULONG                   ulChannel
)
/*++

Routine Description:

  Gets the HW (!) peak meter for Simple Audio Sample.

Arguments:

  ulNode - topology node id

  ulChannel - which channel are we reading?

Return Value:

  LONG - sample peak meter level

--*/
{
    UNREFERENCED_PARAMETER(ulChannel);

    if (ulNode < MAX_TOPOLOGY_NODES)
    {
        return m_PeakMeterControls[ulNode];
    }

    return 0;
} // GetMixerVolume

//=============================================================================
#pragma code_seg("PAGE")
void 
CCsAudioRk3xHW::MixerReset()
/*++

Routine Description:

  Resets the mixer registers.

Arguments:

Return Value:

    void

--*/
{
    PAGED_CODE();

    for (ULONG i=0; i<MAX_TOPOLOGY_NODES; ++i)
    {
        m_PeakMeterControls[i] = PEAKMETER_SIGNED_MAXIMUM/2;
    }
    
    // BUGBUG change this depending on the topology
    m_ulMux = 2;
} // MixerReset
#pragma code_seg()

//=============================================================================
void                        
CCsAudioRk3xHW::SetMixerMux
(
    _In_  ULONG                   ulNode
)
/*++

Routine Description:

  Sets the HW (!) mux selection

Arguments:

  ulNode - topology node id

Return Value:

    void

--*/
{
    m_ulMux = ulNode;
} // SetMixMux
