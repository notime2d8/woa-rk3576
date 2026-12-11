/*++

Copyright (c) Microsoft Corporation All Rights Reserved

Module Name:

    hdmitopo.cpp

Abstract:

    Implementation of topology miniport for the hdmi
--*/

#pragma warning (disable : 4127)

#include "definitions.h"
#include "endpoints.h"
#include "mintopo.h"
#include "hdmitopo.h"
#include "hdmitoptable.h"


#pragma code_seg("PAGE")
//=============================================================================
NTSTATUS
PropertyHandler_HdmiTopoFilter
(
    _In_ PPCPROPERTY_REQUEST      PropertyRequest
)
/*++

Routine Description:

  Redirects property request to miniport object

Arguments:

  PropertyRequest -

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    ASSERT(PropertyRequest);

    DPF_ENTER(("[PropertyHandler_HdmiTopoFilter]"));

    // PropertryRequest structure is filled by portcls. 
    // MajorTarget is a pointer to miniport object for miniports.
    //
    NTSTATUS            ntStatus = STATUS_INVALID_DEVICE_REQUEST;
    PCMiniportTopology  pMiniport = (PCMiniportTopology)PropertyRequest->MajorTarget;

    if (IsEqualGUIDAligned(*PropertyRequest->PropertyItem->Set, KSPROPSETID_Jack))
    {
        if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION)
        {
            ntStatus = pMiniport->PropertyHandlerJackDescription(
                PropertyRequest,
                ARRAYSIZE(HdmiJackDescriptions),
                HdmiJackDescriptions
            );
        }
        else if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION2)
        {
            ntStatus = pMiniport->PropertyHandlerJackDescription2(
                PropertyRequest,
                ARRAYSIZE(HdmiJackDescriptions),
                HdmiJackDescriptions,
                0 // jack capabilities
            );
        }
    }

    return ntStatus;
} // PropertyHandler_HdmiTopoFilter

//=============================================================================
NTSTATUS
PropertyHandler_HdmiTopology
(
    _In_ PPCPROPERTY_REQUEST      PropertyRequest
)
/*++

Routine Description:

  Redirects property request to miniport object

Arguments:

  PropertyRequest -

Return Value:

  NT status code.

--*/
{
    PAGED_CODE();

    ASSERT(PropertyRequest);

    DPF_ENTER(("[PropertyHandler_HdmiTopology]"));

    // PropertryRequest structure is filled by portcls. 
    // MajorTarget is a pointer to miniport object for miniports.
    //
    PCMiniportTopology pMiniport = (PCMiniportTopology)PropertyRequest->MajorTarget;

    return pMiniport->PropertyHandlerGeneric(PropertyRequest);
} // PropertyHandler_HdmiTopology

#ifndef JACKDESC2_PRESENCE_DETECT_CAPABILITY
#define JACKDESC2_PRESENCE_DETECT_CAPABILITY 0x00000001
#endif

//=============================================================================
NTSTATUS
PropertyHandler_HdmiJackTopoFilter
(
    _In_ PPCPROPERTY_REQUEST      PropertyRequest
)
/*++

Routine Description:

  The jack properties of the HDMI topology with presence: as
  PropertyHandler_HdmiTopoFilter, with IsConnected from the display driver
  (CSAudioEndpointTypeHdmi over the CsAudio callback) and the
  presence-detect capability set.  Until the display driver reports, the
  endpoint reads as plugged, as before.

--*/
{
    PAGED_CODE();

    ASSERT(PropertyRequest);

    DPF_ENTER(("[PropertyHandler_HdmiJackTopoFilter]"));

    NTSTATUS            ntStatus = STATUS_INVALID_DEVICE_REQUEST;
    PCMiniportTopology  pMiniport = (PCMiniportTopology)PropertyRequest->MajorTarget;

    if (IsEqualGUIDAligned(*PropertyRequest->PropertyItem->Set, KSPROPSETID_Jack))
    {
        KSJACK_DESCRIPTION  jack = HdmiJackDescBridge;
        PKSJACK_DESCRIPTION jackDescriptions[] = { NULL, &jack };

        jack.IsConnected = pMiniport->IsJackConnected();

        if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION)
        {
            ntStatus = pMiniport->PropertyHandlerJackDescription(
                PropertyRequest,
                ARRAYSIZE(jackDescriptions),
                jackDescriptions
                );
        }
        else if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION2)
        {
            ntStatus = pMiniport->PropertyHandlerJackDescription2(
                PropertyRequest,
                ARRAYSIZE(jackDescriptions),
                jackDescriptions,
                JACKDESC2_PRESENCE_DETECT_CAPABILITY
                );
        }
    }

    return ntStatus;
} // PropertyHandler_HdmiJackTopoFilter

//=============================================================================
NTSTATUS
EventHandler_HdmiJack
(
    _In_ PPCEVENT_REQUEST         EventRequest
)
/*++

Routine Description:

  KSEVENT_PINCAPS_JACKINFOCHANGE on the HDMI topology: the port keeps the
  list, CCsAudioRk3xHW::jack_report generates the event.

--*/
{
    PAGED_CODE();

    ASSERT(EventRequest);

    DPF_ENTER(("[EventHandler_HdmiJack]"));

    PCMiniportTopology pMiniport = (PCMiniportTopology)EventRequest->MajorTarget;

    switch (EventRequest->Verb)
    {
    case PCEVENT_VERB_SUPPORT:
        return STATUS_SUCCESS;

    case PCEVENT_VERB_ADD:
        if (EventRequest->EventEntry != NULL &&
            EventRequest->EventItem->Id == KSEVENT_PINCAPS_JACKINFOCHANGE)
        {
            pMiniport->AddEventToEventList(EventRequest->EventEntry);
            return STATUS_SUCCESS;
        }
        return STATUS_INVALID_PARAMETER;

    case PCEVENT_VERB_REMOVE:
        // The port removes the entry from its list itself.
        return STATUS_SUCCESS;

    default:
        return STATUS_INVALID_PARAMETER;
    }
} // EventHandler_HdmiJack

#pragma code_seg()
