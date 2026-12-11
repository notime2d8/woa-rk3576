/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    minipairs.h

Abstract:

    Local audio endpoint filter definitions. 
--*/

#ifndef _CSAUDIORK3X_MINIPAIRS_H_
#define _CSAUDIORK3X_MINIPAIRS_H_

#include "headphonetopo.h"
#include "hdmitopo.h"
#include "speakertopo.h"
#include "headphonetoptable.h"
#include "hdmitoptable.h"
#include "speakertoptable.h"
#include "speakerwavtable.h"
#include "hdmiwavtable.h"

#include "micjacktopo.h"
#include "micarraytopo.h"
#include "micjacktoptable.h"
#include "micarray1toptable.h"
#include "micarraywavtable.h"
#include "micjacksaiwavtable.h"


NTSTATUS
CreateMiniportWaveRTCsAudioRk3x
( 
    _Out_       PUNKNOWN *,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN,
    _In_        POOL_TYPE,
    _In_        PUNKNOWN,
    _In_opt_    PVOID,
    _In_        PENDPOINT_MINIPAIR
);

NTSTATUS
CreateMiniportTopologyCsAudioRk3x
( 
    _Out_       PUNKNOWN *,
    _In_        REFCLSID,
    _In_opt_    PUNKNOWN,
    _In_        POOL_TYPE,
    _In_        PUNKNOWN,
    _In_opt_    PVOID,
    _In_        PENDPOINT_MINIPAIR
);

//
// Render miniports.
//

/*********************************************************************
* Topology/Wave bridge connection for speaker (internal)             *
*                                                                    *
*              +------+                +------+                      *
*              | Wave |                | Topo |                      *
*              |      |                |      |                      *
* System   --->|0    1|--------------->|0    1|---> Line Out         *
*              |      |                |      |                      *
*              +------+                +------+                      *
*********************************************************************/
static
PHYSICALCONNECTIONTABLE SpeakerTopologyPhysicalConnections[] =
{
    {
        KSPIN_TOPO_WAVEOUT_SOURCE,  // TopologyIn
        KSPIN_WAVE_RENDER3_SOURCE,   // WaveOut
        CONNECTIONTYPE_WAVE_OUTPUT
    }
};

static
ENDPOINT_MINIPAIR SpeakerMiniports =
{
    eOutputDevice,
    L"TopologySpeaker",                                     // make sure this or the template name matches with KSNAME_TopologySpeaker in the inf's [Strings] section 
    NULL,                                                   // optional template name
    CreateMiniportTopologyCsAudioRk3x,
    &SpeakerTopoMiniportFilterDescriptor,
    0, NULL,                                                // Interface properties
    L"WaveSpeaker",                                         // make sure this or the template name matches with KSNAME_WaveSpeaker in the inf's [Strings] section
    NULL,                                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &SpeakerWaveMiniportFilterDescriptor,
    0,                                                      // Interface properties
    NULL,
    SPEAKER_DEVICE_MAX_CHANNELS,
    SpeakerPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(SpeakerPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

static
ENDPOINT_MINIPAIR HeadphoneMiniports =
{
    eOutputDevice,
    L"TopologyHeadphones",                                     // make sure this or the template name matches with KSNAME_TopologySpeaker in the inf's [Strings] section 
    NULL,                                                   // optional template name
    CreateMiniportTopologyCsAudioRk3x,
    &HeadphoneTopoMiniportFilterDescriptor,
    0, NULL,                                                // Interface properties
    L"WaveHeadphones",                                         // make sure this or the template name matches with KSNAME_WaveSpeaker in the inf's [Strings] section
    NULL,                                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &SpeakerWaveMiniportFilterDescriptor,
    0,                                                      // Interface properties
    NULL,
    SPEAKER_DEVICE_MAX_CHANNELS,
    SpeakerPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(SpeakerPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

//
// The headphone endpoint on an RK3576 SAI: the same topology, the wave filter
// and formats of the HDMI endpoint (24 in 32-bit), because the SAI is run with
// 32-bit slots for both.  See hdmiwavtable.h.
//
static
ENDPOINT_MINIPAIR HeadphoneSaiMiniports =
{
    eOutputDevice,
    L"TopologyHeadphonesSai",                               // own KSNAME: the INF gives it its own format
    NULL,                                                   // optional template name
    CreateMiniportTopologyCsAudioRk3x,
    &HeadphoneSaiTopoMiniportFilterDescriptor,              // jack presence from the codec
    0, NULL,                                                // Interface properties
    L"WaveHeadphonesSai",
    NULL,                                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &HdmiWaveMiniportFilterDescriptor,                      // 24 in 32-bit, see hdmiwavtable.h
    0,                                                      // Interface properties
    NULL,
    HDMI_DEVICE_MAX_CHANNELS,
    HdmiPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(HdmiPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_JACK_PRESENCE,                                 // see headphonetoptable.h
};

static
ENDPOINT_MINIPAIR HdmiMiniports =
{
    eOutputDevice,
    L"TopologyHdmi",                                     // make sure this or the template name matches with KSNAME_TopologySpeaker in the inf's [Strings] section 
    NULL,                                                   // optional template name
    CreateMiniportTopologyCsAudioRk3x,
    &HdmiJackTopoMiniportFilterDescriptor,                  // presence from the display driver
    0, NULL,                                                // Interface properties
    L"WaveHdmi",                                         // make sure this or the template name matches with KSNAME_WaveSpeaker in the inf's [Strings] section
    NULL,                                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &HdmiWaveMiniportFilterDescriptor,                      // 24 in 32-bit, see hdmiwavtable.h
    0,                                                      // Interface properties
    NULL,
    HDMI_DEVICE_MAX_CHANNELS,
    HdmiPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(HdmiPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_JACK_PRESENCE,                                 // see hdmitoptable.h
};

//
// The DisplayPort endpoint (RK3576 spdif_tx3 into the DisplayPort controller,
// "rockchip,tplg" = "dp"): the HDMI endpoint's filters, format and presence
// handling under its own interface names, so that the INF names it and a
// board with both shows two different endpoints.
//
static
ENDPOINT_MINIPAIR DpMiniports =
{
    eOutputDevice,
    L"TopologyDp",
    NULL,                                                   // optional template name
    CreateMiniportTopologyCsAudioRk3x,
    &HdmiJackTopoMiniportFilterDescriptor,                  // presence from the display driver
    0, NULL,                                                // Interface properties
    L"WaveDp",
    NULL,                                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &HdmiWaveMiniportFilterDescriptor,                      // 24 in 32-bit, see hdmiwavtable.h
    0,                                                      // Interface properties
    NULL,
    HDMI_DEVICE_MAX_CHANNELS,
    HdmiPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(HdmiPinDeviceFormatsAndModes),
    SpeakerTopologyPhysicalConnections,
    SIZEOF_ARRAY(SpeakerTopologyPhysicalConnections),
    ENDPOINT_JACK_PRESENCE,                                 // see hdmitoptable.h
};

//
// Capture miniports.
//

/*********************************************************************
* Topology/Wave bridge connection for mic array  1 (front)           *
*                                                                    *
*              +------+    +------+                                  *
*              | Topo |    | Wave |                                  *
*              |      |    |      |                                  *
*  Mic in  --->|0    1|===>|0    1|---> Capture Host Pin             *
*              |      |    |      |                                  *
*              +------+    +------+                                  *
*********************************************************************/
static
PHYSICALCONNECTIONTABLE MicArray1TopologyPhysicalConnections[] =
{
    {
        KSPIN_TOPO_BRIDGE,          // TopologyOut
        KSPIN_WAVE_BRIDGE,          // WaveIn
        CONNECTIONTYPE_TOPOLOGY_OUTPUT
    }
};

static
ENDPOINT_MINIPAIR MicArray1Miniports =
{
    eInputDevice,
    L"TopologyMicArray1",                   // make sure this or the template name matches with KSNAME_TopologyMicArray1 in the inf's [Strings] section 
    NULL,                                   // optional template name
    CreateMicArrayMiniportTopology,
    &MicArray1TopoMiniportFilterDescriptor,
    0, NULL,                                // Interface properties
    L"WaveMicArray1",                       // make sure this or the tempalte name matches with KSNAME_WaveMicArray1 in the inf's [Strings] section
    NULL,                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &MicArrayWaveMiniportFilterDescriptor,
    0,                                      // Interface properties
    NULL,
    MICARRAY_DEVICE_MAX_CHANNELS,
    MicArrayPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(MicArrayPinDeviceFormatsAndModes),
    MicArray1TopologyPhysicalConnections,
    SIZEOF_ARRAY(MicArray1TopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

static
ENDPOINT_MINIPAIR MicJackMiniports =
{
    eInputDevice,
    L"TopologyMicJack",                   // make sure this or the template name matches with KSNAME_TopologyMicArray1 in the inf's [Strings] section 
    NULL,                                   // optional template name
    CreateMiniportTopologyCsAudioRk3x,
    &MicJackTopoMiniportFilterDescriptor,
    0, NULL,                                // Interface properties
    L"WaveMicJack",                       // make sure this or the tempalte name matches with KSNAME_WaveMicArray1 in the inf's [Strings] section
    NULL,                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &MicArrayWaveMiniportFilterDescriptor,
    0,                                      // Interface properties
    NULL,
    MICARRAY_DEVICE_MAX_CHANNELS,
    MicArrayPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(MicArrayPinDeviceFormatsAndModes),
    MicArray1TopologyPhysicalConnections,
    SIZEOF_ARRAY(MicArray1TopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};


//
// The jack microphone on an RK3576 SAI: 24 in 32-bit, see micjacksaiwavtable.h.
//
static
ENDPOINT_MINIPAIR MicJackSaiMiniports =
{
    eInputDevice,
    L"TopologyMicJack",                     // same KSNAME as MicJackMiniports
    NULL,                                   // optional template name
    CreateMiniportTopologyCsAudioRk3x,
    &MicJackTopoMiniportFilterDescriptor,
    0, NULL,                                // Interface properties
    L"WaveMicJack",
    NULL,                                   // optional template name
    CreateMiniportWaveRTCsAudioRk3x,
    &MicJackSaiWaveMiniportFilterDescriptor,
    0,                                      // Interface properties
    NULL,
    MICJACKSAI_DEVICE_MAX_CHANNELS,
    MicJackSaiPinDeviceFormatsAndModes,
    SIZEOF_ARRAY(MicJackSaiPinDeviceFormatsAndModes),
    MicArray1TopologyPhysicalConnections,
    SIZEOF_ARRAY(MicArray1TopologyPhysicalConnections),
    ENDPOINT_NO_FLAGS,
};

//=============================================================================
//
// Render miniport pairs. NOTE: the split of render and capture is arbitrary and
// unnessary, this array could contain capture endpoints.
//
static
PENDPOINT_MINIPAIR  g_RenderEndpoints[] = 
{
    &HeadphoneMiniports
};

static
PENDPOINT_MINIPAIR  g_RenderHDMIEndpoints[] =
{
    &HdmiMiniports
};

static
PENDPOINT_MINIPAIR  g_RenderDpEndpoints[] =
{
    &DpMiniports
};

static
PENDPOINT_MINIPAIR  g_RenderSaiJackEndpoints[] =
{
    &HeadphoneSaiMiniports
};

#define g_cRenderEndpoints  (SIZEOF_ARRAY(g_RenderEndpoints))

//=============================================================================
//
// Capture miniport pairs. NOTE: the split of render and capture is arbitrary and
// unnessary, this array could contain render endpoints.
//
static
PENDPOINT_MINIPAIR  g_CaptureEndpoints[] =
{
    &MicJackMiniports
};

static
PENDPOINT_MINIPAIR  g_CaptureSaiJackEndpoints[] =
{
    &MicJackSaiMiniports
};

#define g_cCaptureEndpoints (SIZEOF_ARRAY(g_CaptureEndpoints))

//=============================================================================
//
// Total miniports = # endpoints * 2 (topology + wave).
//
#define g_MaxMiniports  ((g_cRenderEndpoints + g_cCaptureEndpoints) * 2)

#endif // _CSAUDIORK3X_MINIPAIRS_H_
