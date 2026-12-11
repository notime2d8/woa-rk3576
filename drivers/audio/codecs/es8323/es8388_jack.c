/*
 * Headphone jack detection for the ES8388 on an RK3576 SAI (RKCP8388 only).
 *
 * The ES8388 has no jack detect of its own; the board wires the jack's
 * detect switch to a SoC GPIO (TaishanPi 3M: GPIO4_PB0, hp-det-gpios in its
 * device tree).  The firmware describes that line twice in _CRS, as on the
 * SD card detect:
 *
 *   GpioInt (Edge, ActiveBoth, Shared, PullUp)   the line moved
 *   GpioIo  (Shared, PullUp, InputOnly)          read its level
 *
 * and in _DSD:
 *
 *   rockchip,hp-det-gpio-io      which GpioIo of _CRS is the detect line
 *   rockchip,hp-det-active-high  1: high = plugged, 0: low = plugged
 *   rockchip,hp-det-debounce-ms  settle time after the last edge
 *
 * Each edge (re)starts a passive-level timer; when the line has been quiet
 * for the debounce time the driver reads the level and, when it differs from
 * what it last reported, tells csaudiork3x through the CsAudio callback
 * (\Callback\CsAudioCallbackAPI, CSAudioEndpointJackState for the headphone
 * endpoint).  csaudiork3x answers KSPROPERTY_JACK_DESCRIPTION with it and
 * raises KSEVENT_PINCAPS_JACKINFOCHANGE, so Windows marks the Headphones
 * endpoint plugged or unplugged.  When csaudiork3x registers after the
 * codec has started, it gets the current state again.
 *
 * With the jack unplugged the headphone amplifier is switched off (its enable
 * is the first GpioIo, es8388_sai.c), and back on when a plug goes in.
 *
 * Without the _DSD (older firmware), or with a _DSD that has no
 * rockchip,hp-det-gpio-io (a board with no detect line: ROCK 4D, CM5-IO),
 * nothing here runs and the endpoint stays plugged, as before.  Such a board
 * has no GpioInt in _CRS either, and the driver then creates no interrupt
 * object (es8323.c, OnPrepareHardware).
 *
 * A board whose jack is read on an ADC input instead (ROCK 4D: the
 * microphone contact on SARADC channel 3) says so with
 *
 *   rockchip,hp-det-saradc       1: the state comes from rk3xsaradc.sys
 *
 * and no rockchip,hp-det-gpio-io.  The driver then registers on
 * \Callback\Rk3xSaradcJack (protocol in drivers/adc/rk3xsaradc/
 * rk3xsaradc_ioctl.h), asks for the current state, and passes every
 * debounced change on to csaudiork3x and the amplifier gate exactly as a
 * GPIO edge would.  Until the SARADC driver has answered (or when it is not
 * installed) the endpoint stays plugged.
 *
 * Overrides, REG_DWORD in the device's "Device Parameters" key
 * (HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP8388\0\Device Parameters),
 * read at start:
 *   JackDetect    0: do not report jack state at all (default 1)
 *   HpDetInvert   1: the opposite of the firmware's active level (default 0)
 *   JackAmpGate   0: leave the amplifier on when unplugged (default 1)
 * and written by the driver:
 *   JackSetupStatus, JackOpenStatus, JackReadStatus (NTSTATUS),
 *   JackHpDetIndex, JackActiveHigh, JackDebounceMs, JackLevel,
 *   JackConnected, JackEdges, JackChanges, JackNotifies,
 *   JackSaradc (1: following rk3xsaradc), JackSaradcStates
 *
 * Copyright (c) 2026, Jiaxing Hu <gahing@gahingwoo.com>
 * SPDX-License-Identifier: MIT
 */

#include "driver.h"
#include <gpio.h>
#include <reshub.h>
#include <acpiioct.h>
#include <ntstrsafe.h>
#include "../../../adc/rk3xsaradc/rk3xsaradc_ioctl.h"

DEFINE_GUID(ES8388_GUID_ACPI_DSD,
	0xdaffd814, 0x6eba, 0x4d8c, 0x8a, 0x91, 0xbc, 0x9b, 0xbf, 0x4a, 0xa3, 0x01);

#define ES8388_JACK_DEFAULT_DEBOUNCE_MS 150
#define ES8388_JACK_MAX_DEBOUNCE_MS     2000u

//
// The CsAudio callback API, laid out as csaudiork3x's Utilities/hw.h has it.
//
typedef enum {
	EsCsAudioEndpointTypeDSP,
	EsCsAudioEndpointTypeSpeaker,
	EsCsAudioEndpointTypeHeadphone,
	EsCsAudioEndpointTypeMicArray,
	EsCsAudioEndpointTypeMicJack
} ES_CSAUDIO_ENDPOINT_TYPE;

typedef enum {
	EsCsAudioEndpointRegister,
	EsCsAudioEndpointStart,
	EsCsAudioEndpointStop,
	EsCsAudioEndpointOverrideFormat,
	EsCsAudioEndpointJackState
} ES_CSAUDIO_ENDPOINT_REQUEST;

typedef struct {
	UINT16 channels;
	UINT16 frequency;
	UINT16 bitsPerSample;
	UINT16 validBitsPerSample;
	INT32 force32BitOutputContainer;     // BOOL in hw.h; no BOOL in a WDM build
} ES_CSAUDIO_FORMAT_OVERRIDE;

typedef struct {
	UINT32 connected;
} ES_CSAUDIO_JACK_STATE;

typedef struct {
	UINT32 argSz;
	ES_CSAUDIO_ENDPOINT_TYPE endpointType;
	ES_CSAUDIO_ENDPOINT_REQUEST endpointRequest;
	union {
		ES_CSAUDIO_FORMAT_OVERRIDE formatOverride;
		ES_CSAUDIO_JACK_STATE jackState;
	};
} ES_CSAUDIO_ARG, *PES_CSAUDIO_ARG;

// Argument2 of our own notifications, so the callback can skip them.
static int Es8388JackMarker;

/* ------------------------------------------------------------ diagnostics */

static void JackPut(WDFKEY key, PCWSTR name, ULONG value) {
	UNICODE_STRING us;
	RtlInitUnicodeString(&us, name);
	WdfRegistryAssignULong(key, &us, value);
}

static void Es8388JackDiagSave(_In_ PES8323_CONTEXT pDevice) {
	WDFKEY key;

	if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
		return;
	}
	if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(pDevice->FxDevice, PLUGPLAY_REGKEY_DEVICE,
		KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
		return;
	}
	JackPut(key, L"JackSetupStatus", (ULONG)pDevice->JackSetupStatus);
	JackPut(key, L"JackOpenStatus", (ULONG)pDevice->JackOpenStatus);
	JackPut(key, L"JackReadStatus", (ULONG)pDevice->JackReadStatus);
	JackPut(key, L"JackHpDetIndex", pDevice->HpDetIoIndex);
	JackPut(key, L"JackActiveHigh", pDevice->HpDetActiveHigh);
	JackPut(key, L"JackDebounceMs", pDevice->HpDetDebounceMs);
	JackPut(key, L"JackLevel", pDevice->JackLevel);
	JackPut(key, L"JackConnected", pDevice->JackKnown ? pDevice->JackConnected : 0xFFFFFFFF);
	JackPut(key, L"JackEdges", (ULONG)pDevice->JackEdges);
	JackPut(key, L"JackChanges", pDevice->JackChanges);
	JackPut(key, L"JackNotifies", pDevice->JackNotifies);
	JackPut(key, L"SpeakerIdle", pDevice->SpeakersIdle);
	JackPut(key, L"SpeakerIdleOffs", pDevice->SpeakerIdleOffs);
	JackPut(key, L"SpeakerIdleWakes", pDevice->SpeakerIdleWakes);
	JackPut(key, L"StreamActive", (ULONG)pDevice->StreamActive);
	JackPut(key, L"JackSaradc", pDevice->HpDetSaradcActive);
	JackPut(key, L"JackSaradcStates", pDevice->SaradcStates);
	WdfRegistryClose(key);
}

/* ------------------------------------------------------------ _DSD */

static BOOLEAN DsdNameIs(_In_ PACPI_METHOD_ARGUMENT name, _In_ PCSTR str) {
	size_t len = strlen(str);
	return name->Type == ACPI_METHOD_ARGUMENT_STRING &&
		name->DataLength == len + 1 &&
		RtlCompareMemory(name->Data, str, len) == len;
}

static BOOLEAN DsdInteger(_In_ PACPI_METHOD_ARGUMENT value, _Out_ ULONG* out) {
	*out = 0;
	if (value->Type != ACPI_METHOD_ARGUMENT_INTEGER) {
		return FALSE;
	}
	RtlCopyMemory(out, value->Data, min(value->DataLength, sizeof(*out)));
	return TRUE;
}

//
// The jack-detect properties of _DSD.  STATUS_NOT_FOUND when the firmware
// has none of them.  The same pass picks up the routing properties
// (rockchip,output-route, rockchip,input-select) into DsdOutputRoute and
// DsdInputSelect; a _DSD with only those still returns STATUS_NOT_FOUND,
// as a board with no detect line has no jack to report.
//
static NTSTATUS Es8388JackReadDsd(_In_ PES8323_CONTEXT pDevice) {
	ACPI_EVAL_INPUT_BUFFER_EX inputBuffer;
	ACPI_EVAL_OUTPUT_BUFFER outputSizeBuffer;
	WDF_MEMORY_DESCRIPTOR inputMemDesc, outputSizeMemDesc, outputMemDesc;
	WDF_OBJECT_ATTRIBUTES attributes;
	WDFMEMORY outputMemory = NULL;
	PACPI_EVAL_OUTPUT_BUFFER outputBuffer;
	BOOLEAN haveIndex = FALSE;
	NTSTATUS status;

	RtlZeroMemory(&inputBuffer, sizeof(inputBuffer));
	inputBuffer.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE_EX;
	status = RtlStringCchCopyA(inputBuffer.MethodName, sizeof(inputBuffer.MethodName), "_DSD");
	if (!NT_SUCCESS(status)) {
		return status;
	}

	RtlZeroMemory(&outputSizeBuffer, sizeof(outputSizeBuffer));
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inputMemDesc, &inputBuffer, (ULONG)sizeof(inputBuffer));
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outputSizeMemDesc, &outputSizeBuffer, (ULONG)sizeof(outputSizeBuffer));

	status = WdfIoTargetSendInternalIoctlSynchronously(WdfDeviceGetIoTarget(pDevice->FxDevice),
		NULL, IOCTL_ACPI_EVAL_METHOD_EX, &inputMemDesc, &outputSizeMemDesc, NULL, NULL);
	if (status != STATUS_BUFFER_OVERFLOW) {
		// No _DSD, or an empty one.
		return NT_SUCCESS(status) ? STATUS_NOT_FOUND : status;
	}

	// As rk-tplg.cpp: Length, plus the header, to be safe.
	if (outputSizeBuffer.Length > 4096) {
		return STATUS_ACPI_INVALID_DATA;
	}
	size_t outputBufferSize = FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) + outputSizeBuffer.Length;
	if (outputBufferSize < sizeof(ACPI_EVAL_OUTPUT_BUFFER)) {
		outputBufferSize = sizeof(ACPI_EVAL_OUTPUT_BUFFER);
	}

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = pDevice->FxDevice;
	status = WdfMemoryCreate(&attributes, NonPagedPoolNx, ES8323_POOL_TAG, outputBufferSize,
		&outputMemory, (PVOID*)&outputBuffer);
	if (!NT_SUCCESS(status)) {
		return status;
	}
	RtlZeroMemory(outputBuffer, outputBufferSize);
	WDF_MEMORY_DESCRIPTOR_INIT_HANDLE(&outputMemDesc, outputMemory, NULL);

	status = WdfIoTargetSendInternalIoctlSynchronously(WdfDeviceGetIoTarget(pDevice->FxDevice),
		NULL, IOCTL_ACPI_EVAL_METHOD_EX, &inputMemDesc, &outputMemDesc, NULL, NULL);
	if (!NT_SUCCESS(status)) {
		goto exit;
	}
	if (outputBuffer->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE || (outputBuffer->Count % 2) != 0) {
		status = STATUS_ACPI_INVALID_DATA;
		goto exit;
	}

	PUCHAR end = (PUCHAR)outputBuffer + outputBufferSize;
	PACPI_METHOD_ARGUMENT arg = &outputBuffer->Argument[0];
	for (ULONG i = 0; i < outputBuffer->Count; i += 2) {
		PACPI_METHOD_ARGUMENT uuidArg = arg;
		PACPI_METHOD_ARGUMENT packageArg = ACPI_METHOD_NEXT_ARGUMENT(uuidArg);
		arg = ACPI_METHOD_NEXT_ARGUMENT(packageArg);

		if ((PUCHAR)arg > end ||
			uuidArg->Type != ACPI_METHOD_ARGUMENT_BUFFER ||
			uuidArg->DataLength != sizeof(GUID) ||
			packageArg->Type != ACPI_METHOD_ARGUMENT_PACKAGE) {
			break;
		}
		if (RtlCompareMemory(uuidArg->Data, &ES8388_GUID_ACPI_DSD, sizeof(GUID)) != sizeof(GUID)) {
			continue;
		}

		PUCHAR packageEnd = packageArg->Data + packageArg->DataLength;
		for (PACPI_METHOD_ARGUMENT property = (PACPI_METHOD_ARGUMENT)packageArg->Data;
			(PUCHAR)property < packageEnd;
			property = ACPI_METHOD_NEXT_ARGUMENT(property)) {
			if (property->Type != ACPI_METHOD_ARGUMENT_PACKAGE) {
				continue;
			}
			PACPI_METHOD_ARGUMENT name = (PACPI_METHOD_ARGUMENT)property->Data;
			PACPI_METHOD_ARGUMENT value = ACPI_METHOD_NEXT_ARGUMENT(name);
			if ((PUCHAR)value >= property->Data + property->DataLength) {
				continue;
			}
			ULONG v;

			if (DsdNameIs(name, "rockchip,hp-det-gpio-io") && DsdInteger(value, &v)) {
				pDevice->HpDetIoIndex = v;
				haveIndex = TRUE;
			}
			else if (DsdNameIs(name, "rockchip,hp-det-active-high") && DsdInteger(value, &v)) {
				pDevice->HpDetActiveHigh = (v != 0);
			}
			else if (DsdNameIs(name, "rockchip,hp-det-saradc") && DsdInteger(value, &v)) {
				pDevice->HpDetSaradc = (v != 0);
			}
			else if (DsdNameIs(name, "rockchip,hp-det-debounce-ms") && DsdInteger(value, &v)) {
				pDevice->HpDetDebounceMs = min(v, ES8388_JACK_MAX_DEBOUNCE_MS);
			}
			// The analog routing, checked and applied by es8388_sai.c.
			else if (DsdNameIs(name, "rockchip,output-route") && DsdInteger(value, &v)) {
				pDevice->DsdOutputRoute = v;
			}
			else if (DsdNameIs(name, "rockchip,input-select") && DsdInteger(value, &v)) {
				pDevice->DsdInputSelect = v;
			}
			else if (DsdNameIs(name, "rockchip,aw87391-pair") && DsdInteger(value, &v)) {
				pDevice->DsdAw87391Pair = (v == 1);
			}
		}
	}
	status = (haveIndex || pDevice->HpDetSaradc) ? STATUS_SUCCESS : STATUS_NOT_FOUND;

exit:
	WdfObjectDelete(outputMemory);
	return status;
}

/* ------------------------------------------------------------ resources */

VOID Es8388JackSelectGpios(_In_ PES8323_CONTEXT pDevice) {
	ULONG ampIndex = ES8388_NO_INDEX;

	pDevice->HpDetIoIndex = ES8388_NO_INDEX;
	pDevice->HpDetSaradc = FALSE;
	pDevice->DsdOutputRoute = ES8388_NO_INDEX;
	pDevice->DsdAw87391Pair = FALSE;
	pDevice->DsdInputSelect = ES8388_NO_INDEX;
	pDevice->HpDetActiveHigh = TRUE;
	pDevice->HpDetDebounceMs = ES8388_JACK_DEFAULT_DEBOUNCE_MS;
	pDevice->JackSetupStatus = STATUS_NOT_FOUND;

	if (pDevice->Rk3576Sai) {
		pDevice->JackSetupStatus = Es8388JackReadDsd(pDevice);
		if (NT_SUCCESS(pDevice->JackSetupStatus) && pDevice->HpDetSaradc &&
			pDevice->HpDetIoIndex == ES8388_NO_INDEX) {
			// The jack comes from the SARADC driver; no GPIO to check.
		}
		else if (!NT_SUCCESS(pDevice->JackSetupStatus) || pDevice->HpDetIoIndex >= pDevice->GpioIoCount ||
			pDevice->HpDetIoIndex >= ES8388_MAX_GPIOIO) {
			if (NT_SUCCESS(pDevice->JackSetupStatus)) {
				pDevice->JackSetupStatus = STATUS_INVALID_PARAMETER;
			}
			pDevice->HpDetIoIndex = ES8388_NO_INDEX;
		}
	}

	// The amplifier enable: the first GpioIo that is not the detect line.
	for (ULONG i = 0; i < pDevice->GpioIoCount && i < ES8388_MAX_GPIOIO; i++) {
		if (i != pDevice->HpDetIoIndex) {
			ampIndex = i;
			break;
		}
	}
	if (ampIndex != ES8388_NO_INDEX) {
		pDevice->AmpGpioResHubId = pDevice->GpioIoResHubId[ampIndex];
		pDevice->HasAmpGpio = TRUE;
	}
}

static ULONG JackRegDword(WDFKEY key, PCWSTR name, ULONG dflt) {
	UNICODE_STRING us;
	ULONG v;

	RtlInitUnicodeString(&us, name);
	if (NT_SUCCESS(WdfRegistryQueryULong(key, &us, &v))) {
		return v;
	}
	return dflt;
}

static NTSTATUS Es8388JackOpenTarget(_In_ PES8323_CONTEXT pDevice, ULONG shareAccess) {
	WDF_IO_TARGET_OPEN_PARAMS openParams;
	UNICODE_STRING path;
	WCHAR pathBuffer[RESOURCE_HUB_PATH_SIZE];
	LARGE_INTEGER id = pDevice->GpioIoResHubId[pDevice->HpDetIoIndex];

	RtlInitEmptyUnicodeString(&path, pathBuffer, sizeof(pathBuffer));
	NTSTATUS status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, id.LowPart, id.HighPart);
	if (!NT_SUCCESS(status)) {
		return status;
	}

	WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, &path, GENERIC_READ);
	openParams.ShareAccess = shareAccess;
	openParams.CreateDisposition = FILE_OPEN;
	openParams.FileAttributes = FILE_ATTRIBUTE_NORMAL;
	return WdfIoTargetOpen(pDevice->HpDetTarget, &openParams);
}

static VOID Es8388JackTimer(_In_ WDFTIMER timer);
static VOID Es8388JackWork(_In_ WDFWORKITEM workItem);
static VOID Es8388JackCsAudioCallback(PVOID context, PVOID argument1, PVOID argument2);
static VOID Es8388JackSaradcCallback(PVOID context, PVOID argument1, PVOID argument2);

//
// From OnPrepareHardware, after Es8388JackSelectGpios and the SPB target.
// A failure only costs jack detection; the codec still starts.
//
VOID Es8388JackPrepare(_In_ PES8323_CONTEXT pDevice) {
	WDF_OBJECT_ATTRIBUTES attributes;
	WDFKEY key;
	BOOLEAN enabled = TRUE, invert = FALSE;
	NTSTATUS status;

	pDevice->JackOpenStatus = STATUS_NOT_FOUND;
	pDevice->JackAmpGate = TRUE;
	pDevice->HpDetSaradcActive = FALSE;
	pDevice->SaradcConnected = -1;

	BOOLEAN useSaradc = (BOOLEAN)(pDevice->HpDetIoIndex == ES8388_NO_INDEX && pDevice->HpDetSaradc);

	if (pDevice->HpDetIoIndex == ES8388_NO_INDEX && !useSaradc) {
		goto out;
	}

	if (NT_SUCCESS(WdfDeviceOpenRegistryKey(pDevice->FxDevice, PLUGPLAY_REGKEY_DEVICE,
		KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
		enabled = JackRegDword(key, L"JackDetect", 1) != 0;
		invert = JackRegDword(key, L"HpDetInvert", 0) != 0;
		pDevice->JackAmpGate = JackRegDword(key, L"JackAmpGate", 1) != 0;
		WdfRegistryClose(key);
	}
	if (!enabled) {
		pDevice->JackSetupStatus = STATUS_NOT_SUPPORTED;
		goto out;
	}
	if (invert) {
		pDevice->HpDetActiveHigh = !pDevice->HpDetActiveHigh;
	}
	if (useSaradc) {
		goto workitem;
	}

	// The detect line, read only.
	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = pDevice->FxDevice;
	status = WdfIoTargetCreate(pDevice->FxDevice, &attributes, &pDevice->HpDetTarget);
	if (!NT_SUCCESS(status)) {
		pDevice->HpDetTarget = NULL;
		pDevice->JackOpenStatus = status;
		goto out;
	}
	status = Es8388JackOpenTarget(pDevice, 0);
	if (!NT_SUCCESS(status)) {
		// The pin is Shared with the GpioInt; try again sharing the open.
		status = Es8388JackOpenTarget(pDevice, FILE_SHARE_READ | FILE_SHARE_WRITE);
	}
	pDevice->JackOpenStatus = status;
	if (!NT_SUCCESS(status)) {
		DbgPrint("es8323: cannot open the jack-detect GPIO: 0x%x\n", status);
		WdfObjectDelete(pDevice->HpDetTarget);
		pDevice->HpDetTarget = NULL;
		goto out;
	}

	// The debounce timer runs at PASSIVE_LEVEL: it does GPIO and I2C I/O.
	if (!pDevice->JackTimer) {
		WDF_TIMER_CONFIG timerConfig;
		WDF_TIMER_CONFIG_INIT(&timerConfig, Es8388JackTimer);
		timerConfig.AutomaticSerialization = FALSE;
		WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
		attributes.ParentObject = pDevice->FxDevice;
		attributes.ExecutionLevel = WdfExecutionLevelPassive;
		status = WdfTimerCreate(&timerConfig, &attributes, &pDevice->JackTimer);
		if (!NT_SUCCESS(status)) {
			pDevice->JackTimer = NULL;
			pDevice->JackSetupStatus = status;
			goto out;
		}
	}
workitem:
	if (!pDevice->JackWorkItem) {
		WDF_WORKITEM_CONFIG workConfig;
		WDF_WORKITEM_CONFIG_INIT(&workConfig, Es8388JackWork);
		workConfig.AutomaticSerialization = FALSE;
		WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
		attributes.ParentObject = pDevice->FxDevice;
		status = WdfWorkItemCreate(&workConfig, &attributes, &pDevice->JackWorkItem);
		if (!NT_SUCCESS(status)) {
			pDevice->JackWorkItem = NULL;
		}
	}

	// The channel to csaudiork3x; whichever driver comes first creates it.
	{
		UNICODE_STRING name;
		OBJECT_ATTRIBUTES objAttributes;

		RtlInitUnicodeString(&name, L"\\CallBack\\CsAudioCallbackAPI");
		InitializeObjectAttributes(&objAttributes, &name,
			OBJ_KERNEL_HANDLE | OBJ_OPENIF | OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
		status = ExCreateCallback(&pDevice->CsAudioCallback, &objAttributes, TRUE, TRUE);
		if (!NT_SUCCESS(status)) {
			pDevice->CsAudioCallback = NULL;
			pDevice->JackSetupStatus = status;
			goto out;
		}
		pDevice->CsAudioCallbackReg = ExRegisterCallback(pDevice->CsAudioCallback,
			Es8388JackCsAudioCallback, pDevice);
	}

	// The SARADC driver's jack channel; again whichever driver comes first
	// creates it.  Ask for the state now: the answer comes later, from the
	// SARADC driver's work item, and only once it has decided one.
	if (useSaradc) {
		UNICODE_STRING name;
		OBJECT_ATTRIBUTES objAttributes;

		if (!pDevice->JackWorkItem) {
			pDevice->JackSetupStatus = STATUS_INSUFFICIENT_RESOURCES;
			goto out;
		}
		RtlInitUnicodeString(&name, RK3X_SARADC_JACK_CALLBACK_NAME);
		InitializeObjectAttributes(&objAttributes, &name,
			OBJ_KERNEL_HANDLE | OBJ_OPENIF | OBJ_CASE_INSENSITIVE | OBJ_PERMANENT, NULL, NULL);
		status = ExCreateCallback(&pDevice->SaradcCallback, &objAttributes, TRUE, TRUE);
		if (!NT_SUCCESS(status)) {
			pDevice->SaradcCallback = NULL;
			pDevice->JackSetupStatus = status;
			goto out;
		}
		pDevice->SaradcCallbackReg = ExRegisterCallback(pDevice->SaradcCallback,
			Es8388JackSaradcCallback, pDevice);
		if (!pDevice->SaradcCallbackReg) {
			ObDereferenceObject(pDevice->SaradcCallback);
			pDevice->SaradcCallback = NULL;
			pDevice->JackSetupStatus = STATUS_INSUFFICIENT_RESOURCES;
			goto out;
		}
		pDevice->HpDetSaradcActive = TRUE;
		ExNotifyCallback(pDevice->SaradcCallback, RK3X_SARADC_JACK_QUERY, NULL);
	}
	pDevice->JackSetupStatus = STATUS_SUCCESS;

out:
	Es8388JackDiagSave(pDevice);
}

VOID Es8388JackRelease(_In_ PES8323_CONTEXT pDevice) {
	if (pDevice->JackTimer) {
		WdfTimerStop(pDevice->JackTimer, TRUE);
	}
	if (pDevice->CsAudioCallbackReg) {
		ExUnregisterCallback(pDevice->CsAudioCallbackReg);
		pDevice->CsAudioCallbackReg = NULL;
	}
	if (pDevice->SaradcCallbackReg) {
		ExUnregisterCallback(pDevice->SaradcCallbackReg);
		pDevice->SaradcCallbackReg = NULL;
	}
	pDevice->HpDetSaradcActive = FALSE;
	if (pDevice->JackWorkItem) {
		WdfWorkItemFlush(pDevice->JackWorkItem);
	}
	if (pDevice->CsAudioCallback) {
		ObDereferenceObject(pDevice->CsAudioCallback);
		pDevice->CsAudioCallback = NULL;
	}
	if (pDevice->SaradcCallback) {
		ObDereferenceObject(pDevice->SaradcCallback);
		pDevice->SaradcCallback = NULL;
	}
	if (pDevice->HpDetTarget) {
		WdfIoTargetClose(pDevice->HpDetTarget);
		WdfObjectDelete(pDevice->HpDetTarget);
		pDevice->HpDetTarget = NULL;
	}
	pDevice->JackInD0 = FALSE;
}

/* ------------------------------------------------------------ state */

static VOID Es8388JackNotify(_In_ PES8323_CONTEXT pDevice) {
	ES_CSAUDIO_ARG arg;

	if (!pDevice->CsAudioCallback || !pDevice->JackKnown) {
		return;
	}
	RtlZeroMemory(&arg, sizeof(arg));
	arg.argSz = sizeof(arg);
	arg.endpointType = EsCsAudioEndpointTypeHeadphone;
	arg.endpointRequest = EsCsAudioEndpointJackState;
	// Both outputs share this playback endpoint on Vita Pro.
	arg.jackState.connected = (pDevice->JackConnected || pDevice->SpeakersOn) ? 1 : 0;
	ExNotifyCallback(pDevice->CsAudioCallback, &arg, &Es8388JackMarker);
	pDevice->JackNotifies++;
}

static NTSTATUS Es8388JackRead(_In_ PES8323_CONTEXT pDevice, _Out_ UCHAR* level) {
	WDF_MEMORY_DESCRIPTOR outDesc;

	*level = 0;
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, level, sizeof(*level));
	return WdfIoTargetSendIoctlSynchronously(pDevice->HpDetTarget, NULL,
		IOCTL_GPIO_READ_PINS, NULL, &outDesc, NULL, NULL);
}

//
// The line has been quiet for the debounce time: read it and report a change.
//
static VOID Es8388JackTimer(_In_ WDFTIMER timer) {
	WDFDEVICE device = (WDFDEVICE)WdfTimerGetParentObject(timer);
	PES8323_CONTEXT pDevice = GetDeviceContext(device);
	UCHAR level;

	if (!pDevice->HpDetTarget || !pDevice->JackInD0) {
		return;
	}

	pDevice->JackReadStatus = Es8388JackRead(pDevice, &level);
	if (!NT_SUCCESS(pDevice->JackReadStatus)) {
		Es8388JackDiagSave(pDevice);
		return;
	}
	pDevice->JackLevel = level & 1;

	BOOLEAN connected = ((level & 1) != 0) == pDevice->HpDetActiveHigh;
	BOOLEAN changed = !pDevice->JackKnown || connected != pDevice->JackConnected;
	pDevice->JackConnected = connected;
	pDevice->JackKnown = TRUE;

	BOOLEAN speakersWereOn = pDevice->SpeakersOn;
	if (pDevice->SpeakersReady && speakersWereOn && connected) {
		Es8388SetSpeakers(pDevice, FALSE);
	}
	if (pDevice->JackAmpGate && pDevice->AmpGpioTarget &&
		(pDevice->AmpWriteValue != (ULONG)connected || !NT_SUCCESS(pDevice->AmpWriteStatus))) {
		Es8388SaiSetAmp(pDevice, connected);
	}
	if (pDevice->SpeakersReady && !connected && !pDevice->SpeakersOn) {
		Es8388SetSpeakers(pDevice, TRUE);
	}

	if (changed || speakersWereOn != pDevice->SpeakersOn) {
		pDevice->JackChanges++;
		Es8388JackNotify(pDevice);
	}
	Es8388JackDiagSave(pDevice);
}

//
// The latest state rk3xsaradc sent, applied the way Es8388JackTimer applies
// a GPIO level.  Work item, PASSIVE_LEVEL.
//
static VOID Es8388JackSaradcApply(_In_ PES8323_CONTEXT pDevice) {
	LONG state = InterlockedCompareExchange(&pDevice->SaradcConnected, 0, 0);

	if (!pDevice->HpDetSaradcActive || state < 0) {
		return;
	}
	BOOLEAN connected = (state != 0);
	BOOLEAN changed = !pDevice->JackKnown || connected != pDevice->JackConnected;
	pDevice->JackConnected = connected;
	pDevice->JackKnown = TRUE;
	pDevice->JackLevel = (ULONG)state;

	if (pDevice->JackInD0 && pDevice->JackAmpGate && pDevice->AmpGpioTarget &&
		(pDevice->AmpWriteValue != (ULONG)connected || !NT_SUCCESS(pDevice->AmpWriteStatus))) {
		Es8388SaiSetAmp(pDevice, connected);
	}
	if (changed) {
		pDevice->JackChanges++;
	}
	Es8388JackDiagSave(pDevice);
}

// csaudiork3x (re)started: give it the state it missed.  Also where a
// state from rk3xsaradc lands.
static VOID Es8388JackWork(_In_ WDFWORKITEM workItem) {
	WDFDEVICE device = (WDFDEVICE)WdfWorkItemGetParentObject(workItem);
	PES8323_CONTEXT pDevice = GetDeviceContext(device);

	Es8388JackSaradcApply(pDevice);
	Es8388SpeakerIdleApply(pDevice);
	Es8388JackNotify(pDevice);
}

//
// \Callback\Rk3xSaradcJack.  Only RK3X_SARADC_JACK_STATE matters here; our
// own query (and anyone else's) comes through too and is ignored.  The
// info is valid only during the call: copy what is needed and queue.
//
static VOID Es8388JackSaradcCallback(PVOID context, PVOID argument1, PVOID argument2) {
	PES8323_CONTEXT pDevice = (PES8323_CONTEXT)context;
	PRK3X_SARADC_JACK_INFO info = (PRK3X_SARADC_JACK_INFO)argument2;

	if (!pDevice || argument1 != RK3X_SARADC_JACK_STATE || !info ||
		info->Size < sizeof(RK3X_SARADC_JACK_INFO) || !info->Known) {
		return;
	}
	InterlockedExchange(&pDevice->SaradcConnected, info->Connected ? 1 : 0);
	pDevice->SaradcStates++;
	if (pDevice->JackWorkItem) {
		WdfWorkItemEnqueue(pDevice->JackWorkItem);
	}
}

static VOID Es8388JackCsAudioCallback(PVOID context, PVOID argument1, PVOID argument2) {
	PES8323_CONTEXT pDevice = (PES8323_CONTEXT)context;
	PES_CSAUDIO_ARG arg = (PES_CSAUDIO_ARG)argument1;

	if (argument2 == &Es8388JackMarker || !pDevice || !arg ||
		arg->argSz < RTL_SIZEOF_THROUGH_FIELD(ES_CSAUDIO_ARG, endpointRequest)) {
		return;
	}
	// csaudiork3x announces itself with a DSP Register.  Do not call back
	// into the callback object from here: queue it.
	if (arg->endpointType == EsCsAudioEndpointTypeDSP &&
		arg->endpointRequest == EsCsAudioEndpointRegister &&
		pDevice->JackWorkItem) {
		WdfWorkItemEnqueue(pDevice->JackWorkItem);
	}
	// The playback stream (csaudiork3x's "Headphone" endpoint is its one
	// output, speakers included) starts or stops: the amplifiers' idle gate.
	// A Register is answered with a Stop by csaudiork3x; that only restarts
	// the idle time.
	if (arg->endpointType == EsCsAudioEndpointTypeHeadphone) {
		if (arg->endpointRequest == EsCsAudioEndpointStart) {
			InterlockedExchange(&pDevice->StreamActive, 1);
			if (pDevice->JackWorkItem) {
				WdfWorkItemEnqueue(pDevice->JackWorkItem);
			}
		} else if (arg->endpointRequest == EsCsAudioEndpointStop) {
			pDevice->StreamStopTime.QuadPart = (LONGLONG)KeQueryInterruptTime();
			InterlockedExchange(&pDevice->StreamActive, 0);
		}
	}
}

/* ------------------------------------------------------------ power, interrupt */

VOID Es8388JackD0Entry(_In_ PES8323_CONTEXT pDevice) {
	pDevice->JackInD0 = TRUE;
	if (pDevice->HpDetSaradcActive && pDevice->JackWorkItem) {
		// The amplifier was just switched on; gate it on the state we have.
		WdfWorkItemEnqueue(pDevice->JackWorkItem);
	}
	if (pDevice->JackTimer && pDevice->HpDetTarget) {
		// The first read, once the line has settled after power-up.
		WdfTimerStart(pDevice->JackTimer, WDF_REL_TIMEOUT_IN_MS(pDevice->HpDetDebounceMs));
	}
}

VOID Es8388JackD0Exit(_In_ PES8323_CONTEXT pDevice) {
	// The framework has disabled the interrupt already.
	pDevice->JackInD0 = FALSE;
	if (pDevice->JackTimer) {
		WdfTimerStop(pDevice->JackTimer, TRUE);
	}
}

// From the passive-level ISR: an edge on the detect line.
VOID Es8388JackInterrupt(_In_ PES8323_CONTEXT pDevice) {
	InterlockedIncrement(&pDevice->JackEdges);
	if (pDevice->JackTimer && pDevice->HpDetTarget && pDevice->JackInD0) {
		// Restarted by every edge: it fires once the line is quiet.
		WdfTimerStart(pDevice->JackTimer, WDF_REL_TIMEOUT_IN_MS(pDevice->HpDetDebounceMs));
	}
}
