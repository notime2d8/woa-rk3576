#if !defined(_ES8323_H_)
#define _ES8323_H_

#pragma warning(disable:4200)  // suppress nameless struct/union warning
#pragma warning(disable:4201)  // suppress nameless struct/union warning
#pragma warning(disable:4214)  // suppress bit field types other than int warning
#include <initguid.h>
#include <wdm.h>

#pragma warning(default:4200)
#pragma warning(default:4201)
#pragma warning(default:4214)
#include <wdf.h>

#pragma warning(disable:4201)  // suppress nameless struct/union warning
#pragma warning(disable:4214)  // suppress bit field types other than int warning
#include <hidport.h>

#include "es8323.h"
#include "spb.h"

//
// String definitions
//

#define DRIVERNAME                 "es8323.sys: "

#define ES8323_POOL_TAG            (ULONG) '8323'
#define ES8323_HARDWARE_IDS        L"CoolStar\\ES8323\0\0"
#define ES8323_HARDWARE_IDS_LENGTH sizeof(ES8323_HARDWARE_IDS)

#define NTDEVICE_NAME_STRING       L"\\Device\\ES8323"
#define SYMBOLIC_NAME_STRING       L"\\DosDevices\\ES8323"

#define true 1
#define false 0

#define ES8388_MAX_GPIOIO   4
#define ES8388_NO_INDEX     0xFFFFFFFF

//
// Analog routing of the ES8388 on an RK3576 SAI (es8388_sai.c), from the
// _DSD properties rockchip,output-route and rockchip,input-select.
//
#define ES8388_ROUTE_OUT1   0x1         // LOUT1/ROUT1
#define ES8388_ROUTE_OUT2   0x2         // LOUT2/ROUT2
#define ES8388_ROUTE_ALL    (ES8388_ROUTE_OUT1 | ES8388_ROUTE_OUT2)

#define ES8388_INPUT_LIN1   1           // LINPUT1/RINPUT1, single ended
#define ES8388_INPUT_LIN2   2           // LINPUT2/RINPUT2, single ended
#define ES8388_INPUT_DIFF1  3           // LINPUT1 - RINPUT1, differential
#define ES8388_INPUT_DIFF2  4           // LINPUT2 - RINPUT2, differential

typedef struct _ES8323_CONTEXT
{

	//
	// Handle back to the WDFDEVICE
	//

	WDFDEVICE FxDevice;

	WDFQUEUE ReportQueue;

	SPB_CONTEXT I2CContext;

	// The Vita Pro codec has two additional I2C resources, in left/right order.
	LARGE_INTEGER SpeakerId[2];
	WDFIOTARGET SpeakerTarget[2];
	BOOLEAN DsdAw87391Pair;
	BOOLEAN SpeakersReady;
	BOOLEAN SpeakersOn;
	UCHAR SpeakerLevel;         // LOUT2/ROUT2 as last written for the speakers
	UCHAR HeadphoneLevel;       // LOUT1/ROUT1 as last written (Es8388HeadphoneLevel)
	// Idle gate (1.0.0.17): the amplifiers are shut down while no playback
	// stream runs. SpeakersOn stays TRUE (the route is still the speakers).
	BOOLEAN SpeakersIdle;       // amplifiers off because nothing plays
	volatile LONG StreamActive; // csaudiork3x's output stream runs
	LARGE_INTEGER StreamStopTime; // KeQueryInterruptTime at the last stop
	ULONG SpeakerIdleOffMs;     // "SpeakerIdleOffMs", 0: never (default 5000)
	KMUTEX SpeakerLock;         // amplifier writes: jack timer, work items
	ULONG SpeakerIdleOffs;      // counts, saved with the jack diagnostics
	ULONG SpeakerIdleWakes;

	BOOLEAN ConnectInterrupt;

	//
	// The jack-detect GpioInt, created in OnPrepareHardware only when _CRS
	// has an interrupt; NULL on a board with no detect line.
	//
	WDFINTERRUPT Interrupt;

	//
	// Bound as RKCP8388: an ES8388 on an RK3576 SAI (see es8388_sai.c).
	// The SAI sends 32-bit slots, so the codec runs 24-bit I2S.
	//
	BOOLEAN Rk3576Sai;

	//
	// Analog routing (es8388_sai.c).  Dsd*: as _DSD gives them,
	// ES8388_NO_INDEX when absent; OutputRoute/InputSelect: what the
	// power-up sequence uses (TaishanPi 3M wiring unless told otherwise).
	//
	ULONG DsdOutputRoute;
	ULONG DsdInputSelect;
	ULONG OutputRoute;
	ULONG InputSelect;
	BOOLEAN CaptureAlc;

	//
	// Optional GpioIo: the enable of an amplifier after LOUT1/ROUT1, driven
	// high in D0 and low before the codec is powered down.
	//
	BOOLEAN HasAmpGpio;
	LARGE_INTEGER AmpGpioResHubId;
	WDFIOTARGET AmpGpioTarget;

	//
	// Diagnostics (es8388_diag.c): results of the last power-up, and a
	// periodic dump of the codec and SoC registers into the device's
	// "Device Parameters" key.
	//
	NTSTATUS InitStatus;
	ULONG InitFailedReg;
	NTSTATUS AmpOpenStatus;
	NTSTATUS AmpWriteStatus;
	ULONG AmpWriteValue;
	WDFTIMER DiagTimer;
	WDFWORKITEM DiagWorkItem;
	ULONG DiagCount;

	//
	// The GpioIo connections of _CRS, in order.  RKCP8388: the jack-detect
	// line is the one _DSD names (es8388_jack.c), the amplifier enable the
	// first of the others.
	//
	ULONG GpioIoCount;
	LARGE_INTEGER GpioIoResHubId[ES8388_MAX_GPIOIO];

	//
	// Headphone jack detection (es8388_jack.c).
	//
	ULONG HpDetIoIndex;             // ES8388_NO_INDEX: none
	BOOLEAN HpDetActiveHigh;
	ULONG HpDetDebounceMs;
	BOOLEAN JackAmpGate;
	WDFIOTARGET HpDetTarget;
	WDFTIMER JackTimer;
	WDFWORKITEM JackWorkItem;
	PCALLBACK_OBJECT CsAudioCallback;
	PVOID CsAudioCallbackReg;
	BOOLEAN JackInD0;
	BOOLEAN JackKnown;
	BOOLEAN JackConnected;
	ULONG JackLevel;
	volatile LONG JackEdges;
	ULONG JackChanges;
	ULONG JackNotifies;
	NTSTATUS JackSetupStatus;
	NTSTATUS JackOpenStatus;
	NTSTATUS JackReadStatus;

	//
	// Jack state from rk3xsaradc.sys instead of a GPIO (ROCK 4D: the jack
	// is read on SARADC channel 3), when _DSD has rockchip,hp-det-saradc
	// and no detect GpioIo (es8388_jack.c).
	//
	BOOLEAN HpDetSaradc;            // _DSD asks for it
	BOOLEAN HpDetSaradcActive;      // registered on \Callback\Rk3xSaradcJack
	PCALLBACK_OBJECT SaradcCallback;
	PVOID SaradcCallbackReg;
	volatile LONG SaradcConnected;  // -1 nothing heard yet, else 0/1
	ULONG SaradcStates;             // STATE notifications received

} ES8323_CONTEXT, *PES8323_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(ES8323_CONTEXT, GetDeviceContext)

//
// Function definitions
//

BOOLEAN Es8388SaiIsBound(_In_ WDFDEVICE FxDevice);
VOID Es8388OpenSpeakers(_In_ PES8323_CONTEXT Device);
VOID Es8388CloseSpeakers(_In_ PES8323_CONTEXT Device);
VOID Es8388SetSpeakers(_In_ PES8323_CONTEXT Device, BOOLEAN Enable);
VOID Es8388SpeakerBoostPoll(_In_ PES8323_CONTEXT Device);
VOID Es8388HeadphoneBoostPoll(_In_ PES8323_CONTEXT Device);
VOID Es8388SpeakerIdleApply(_In_ PES8323_CONTEXT Device);
NTSTATUS Es8388SaiOpenAmpGpio(_In_ PES8323_CONTEXT pDevice);
VOID Es8388SaiCloseAmpGpio(_In_ PES8323_CONTEXT pDevice);
VOID Es8388SaiSelectRoute(_In_ PES8323_CONTEXT pDevice);
NTSTATUS Es8388SaiPowerUp(_In_ PES8323_CONTEXT pDevice);
VOID Es8388SaiPowerDown(_In_ PES8323_CONTEXT pDevice);
NTSTATUS Es8388SaiSetAmp(_In_ PES8323_CONTEXT pDevice, BOOLEAN on);
VOID Es8388JackSelectGpios(_In_ PES8323_CONTEXT pDevice);
VOID Es8388JackPrepare(_In_ PES8323_CONTEXT pDevice);
VOID Es8388JackRelease(_In_ PES8323_CONTEXT pDevice);
VOID Es8388JackD0Entry(_In_ PES8323_CONTEXT pDevice);
VOID Es8388JackD0Exit(_In_ PES8323_CONTEXT pDevice);
VOID Es8388JackInterrupt(_In_ PES8323_CONTEXT pDevice);
NTSTATUS Es8388DiagCreate(_In_ PES8323_CONTEXT pDevice);
VOID Es8388DiagStart(_In_ PES8323_CONTEXT pDevice);
VOID Es8388DiagStop(_In_ PES8323_CONTEXT pDevice);
NTSTATUS es8323_reg_read(_In_ PES8323_CONTEXT pDevice, UINT8 reg, UINT8* data);
NTSTATUS es8323_reg_write(_In_ PES8323_CONTEXT pDevice, UINT8 reg, UINT8 data);

DRIVER_INITIALIZE DriverEntry;

EVT_WDF_DRIVER_UNLOAD Es8323DriverUnload;

EVT_WDF_DRIVER_DEVICE_ADD Es8323EvtDeviceAdd;

EVT_WDFDEVICE_WDM_IRP_PREPROCESS Es8323EvtWdmPreprocessMnQueryId;

EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL Es8323EvtInternalDeviceControl;

//
// Helper macros
//

#define DEBUG_LEVEL_ERROR   1
#define DEBUG_LEVEL_INFO    2
#define DEBUG_LEVEL_VERBOSE 3

#define DBG_INIT  1
#define DBG_PNP   2
#define DBG_IOCTL 4

#if 0
#define Es8323Print(dbglevel, dbgcatagory, fmt, ...) {          \
    if (Es8323DebugLevel >= dbglevel &&                         \
        (Es8323DebugCatagories && dbgcatagory))                 \
		    {                                                           \
        DbgPrint(DRIVERNAME);                                   \
        DbgPrint(fmt, __VA_ARGS__);                             \
		    }                                                           \
}
#else
#define Es8323Print(dbglevel, fmt, ...) {                       \
}
#endif
#endif