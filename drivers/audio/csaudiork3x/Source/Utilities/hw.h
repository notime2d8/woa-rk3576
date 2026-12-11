/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    hw.h

Abstract:

    Declaration of Simple Audio Sample HW class. 
    Simple Audio Sample HW has an array for storing mixer and volume settings
    for the topology.
--*/

#ifndef _CSAUDIORK3X_HW_H_
#define _CSAUDIORK3X_HW_H_

typedef enum {
    CSAudioEndpointTypeDSP,
    CSAudioEndpointTypeSpeaker,
    CSAudioEndpointTypeHeadphone,
    CSAudioEndpointTypeMicArray,
    CSAudioEndpointTypeMicJack,
    //
    // HDMI: sent by the display driver that owns the HDMI controller
    // (wddm-mali-g52 maliwddm, HdmiAudioJack), with CSAudioEndpointJackState:
    // HDMI can carry audio now (1: a monitor with HDMI audio is there and
    // driven) or not (0).  Appended, so the values above keep their numbers.
    //
    CSAudioEndpointTypeHdmi,
    //
    // DisplayPort (USB-C Alt Mode): the same report for the "dp" topology,
    // sent by the same display driver when a DisplayPort sink with audio is
    // driven.  Appended.
    //
    CSAudioEndpointTypeDp
} CSAudioEndpointType;

typedef enum {
    CSAudioEndpointRegister,
    CSAudioEndpointStart,
    CSAudioEndpointStop,
    CSAudioEndpointOverrideFormat,
    //
    // Sent by a codec driver (es8323.sys for RKCP8388): the jack of
    // endpointType is now plugged (jackState.connected = 1) or not (0).
    // Appended, so the values above keep their numbers.
    //
    CSAudioEndpointJackState
} CSAudioEndpointRequest;

typedef struct CSAUDIOFORMATOVERRIDE {
    UINT16 channels;
    UINT16 frequency;
    UINT16 bitsPerSample;
    UINT16 validBitsPerSample;
    BOOL force32BitOutputContainer;
} CsAudioFormatOverride;

typedef struct CSAUDIOJACKSTATE {
    UINT32 connected;
} CsAudioJackState;

typedef struct CSAUDIOARG {
    UINT32 argSz;
    CSAudioEndpointType endpointType;
    CSAudioEndpointRequest endpointRequest;
    union {
        CsAudioFormatOverride formatOverride;
        CsAudioJackState jackState;
    };
} CsAudioArg, * PCsAudioArg;

#define USERKHW 1

#if USERKHW
#include "rk3x.h"
#include "sai.h"
#include "spdif.h"
#include <pl330dma.h>

union baseaddr {
    PVOID Base;
    UINT8* baseptr;
};

typedef struct _PCI_BAR {
    union baseaddr Base;
    PHYSICAL_ADDRESS PhysAddr;
    ULONG Len;
} PCI_BAR, * PPCI_BAR;

struct rk_stream {
    UINT32 bufferBytes;
    BOOLEAN isActive;

    PHYSICAL_ADDRESS bufferBaseAddress;
    BOOLEAN recording;
    HANDLE dmaThread;
};

// Counters for diag_save() (hw.cpp), per direction.  Diagnostics only.
struct rk_diag {
    ULONG programCalls;
    ULONG programStatus;        // NTSTATUS of the last rk3x_program_dma
    ULONG getChannelNull;
    ULONG submitStatus;         // NTSTATUS of the last SubmitAudioDMA
    ULONG bufferPhysHigh;
    ULONG bufferPhysLow;
    ULONG bufferBytes;
    ULONG playCalls;
    ULONG playNoThread;
    ULONG playAlreadyActive;
    ULONG playStarted;
    ULONG stopCalls;
    ULONG freeChannelFail;
};

#include "adsp.h"

#define JACK_TPLG "i2s-jack"
#define HDMI_TPLG "hdmi"
#define DP_TPLG "dp"

#endif

//=============================================================================
// Defines
//=============================================================================
// BUGBUG we should dynamically allocate this...
#define MAX_TOPOLOGY_NODES      20

//=============================================================================
// Classes
//=============================================================================
///////////////////////////////////////////////////////////////////////////////
// CCsAudioRk3xHW
// This class represents virtual Simple Audio Sample HW. An array representing volume
// registers and mute registers.

class CCsAudioRk3xHW
{
public:
    int CsAudioArg2;
    void CSAudioAPICalled(CsAudioArg arg);

    //
    // Headphone jack presence (csaudioapi.cpp).  The codec driver reports
    // it through the CsAudio callback; the headphone topology miniport of
    // the SAI endpoint registers its port events here, so a change raises
    // KSEVENT_PINCAPS_JACKINFOCHANGE on its bridge pin.  Until the codec
    // reports, the jack reads as plugged, as it always did.
    //
    // On the "hdmi" topology the same jack is the HDMI endpoint's, reported
    // by the display driver as CSAudioEndpointTypeHdmi, and on the "dp"
    // topology the DisplayPort endpoint's (CSAudioEndpointTypeDp); each
    // instance takes only its own topology's reports.
    //
    void jack_register(_In_ PPORTEVENTS portEvents, _In_ ULONG pinId);
    void jack_unregister(_In_ PPORTEVENTS portEvents);
    BOOLEAN jack_connected();

private:
    KGUARDED_MUTEX jackLock;
    PPORTEVENTS jackPortEvents;     // not referenced: the miniport unregisters first
    ULONG jackPinId;
    BOOLEAN jackIsConnected;
    BOOLEAN jackReported;
    ULONG jackReports;
    ULONG jackEvents;
    void jack_report(BOOLEAN connected);
    void jack_diag_save();

private:
    PCALLBACK_OBJECT CSAudioAPICallback;
    PVOID CSAudioAPICallbackObj;

    NTSTATUS CSAudioAPIInit();
    NTSTATUS CSAudioAPIDeinit();
    CSAudioEndpointType GetCSAudioEndpoint(eDeviceType deviceType);
    eDeviceType GetDeviceType(CSAudioEndpointType endpointType);

protected:
    LONG                        m_PeakMeterControls[MAX_TOPOLOGY_NODES];
    ULONG                       m_ulMux;            // Mux selection
    BOOL                        m_bDevSpecific;
    INT                         m_iDevSpecific;
    UINT                        m_uiDevSpecific;
#if USERKHW
    WDFDEVICE m_wdfDevice;
    RKDSP_BUS_INTERFACE m_rkdspInterface;
    PCI_BAR m_MMIO;
    PL330DMA_INTERFACE_STANDARD m_DMAInterface;

public:
    RK_TPLG rkTPLG;
    BOOLEAN isJack;
    BOOLEAN isHdmi;     // the "hdmi" topology: jack from the display driver
    BOOLEAN isSai;      // RK3576 SAI instead of the RK3588 I2S/TDM block
    BOOLEAN isDp;       // the "dp" topology: jack from the display driver, as HDMI
    BOOLEAN isSpdif;    // Rockchip SPDIF transmitter (RK3576 spdif_tx3 into DP)
    PDEVICE_OBJECT diagPdo;     // set by CAdapterCommon::Init; NULL = no diag
    void diag_event(BOOLEAN capture, ULONG id, ULONG value);

protected:
    struct rk_stream outputStream;
    struct rk_stream inputStream;
    struct rk_diag outputDiag;
    struct rk_diag inputDiag;
    ULONG initCalls;
    ULONG evCount[2][DIAG_EV_COUNT];
    ULONG evLast[2][DIAG_EV_COUNT];
    void diag_save();

    UINT32 i2s_read32(UINT32 reg);
    void i2s_write32(UINT32 reg, UINT32 val);
    void i2s_update32(UINT32 reg, UINT32 mask, UINT32 val);

    NTSTATUS connectDMA();

    // SAI (RK3576), hw.cpp
    BOOLEAN sai_poll(UINT32 reg, UINT32 mask, UINT32 want);
    NTSTATUS sai_init();
    void sai_deinit();
    void sai_set_paths();
    void sai_play(eDeviceType deviceType);
    void sai_stop(eDeviceType deviceType);
    BOOLEAN sai_irq();

    // SPDIF transmitter (RK3576 spdif_tx3), hw.cpp
    NTSTATUS spdif_init();
    void spdif_deinit();
    void spdif_play();
    void spdif_stop();
#endif

public:
    CCsAudioRk3xHW(_In_  PRKDSP_BUS_INTERFACE           AdspInterface, _In_ WDFDEVICE wdfDevice);
    ~CCsAudioRk3xHW();

    bool                        ResourcesValidated();

    NTSTATUS rk3x_init();
    NTSTATUS rk3x_deinit();

    BOOLEAN rk3x_irq();

    struct rk_stream* rk_get_stream(eDeviceType deviceType);

    NTSTATUS rk3x_program_dma(eDeviceType deviceType, PMDL mdl, IPortWaveRTStream* stream, UINT32 byteCount);
    NTSTATUS rk3x_program_dma_inner(eDeviceType deviceType, PMDL mdl, IPortWaveRTStream* stream, UINT32 byteCount, struct rk_diag* diag);
    NTSTATUS rk3x_play(eDeviceType deviceType);
    NTSTATUS rk3x_stop(eDeviceType deviceType);
    NTSTATUS rk3x_current_position(eDeviceType deviceType, UINT32* linkPos, UINT64* linearPos);
    
    void                        MixerReset();
    BOOL                        bGetDevSpecific();
    void                        bSetDevSpecific
    (
        _In_  BOOL                bDevSpecific
    );
    INT                         iGetDevSpecific();
    void                        iSetDevSpecific
    (
        _In_  INT                 iDevSpecific
    );
    UINT                        uiGetDevSpecific();
    void                        uiSetDevSpecific
    (
        _In_  UINT                uiDevSpecific
    );
    ULONG                       GetMixerMux();
    void                        SetMixerMux
    (
        _In_  ULONG               ulNode
    );
    
    LONG                        GetMixerPeakMeter
    (   
        _In_  ULONG               ulNode,
        _In_  ULONG               ulChannel
    );

protected:
private:
};
typedef CCsAudioRk3xHW    *PCCsAudioRk3xHW;

#endif  // _CSAUDIORK3X_HW_H_
