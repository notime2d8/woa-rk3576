/*
 * ES8388 on an RK3576 SAI (ACPI\RKCP8388).
 *
 * The RK3588 boards this driver came from feed the codec 16-bit I2S from the
 * I2S/TDM block.  On RK3576 the codec sits on a SAI that csaudiork3x runs as
 * bit-clock and frame master with two 32-bit slots per frame and 24 valid
 * bits in each (the same format as its HDMI endpoint).  The codec is the I2S
 * slave, MCLK = 256 fs = 12.288 MHz from the SoC (set by the firmware), one
 * shared LRCK for the DAC and the ADC.
 *
 * Register values come from the Everest ES8388 datasheet (Revision 5.0, July
 * 2018, section 6, register descriptions) and the ES8388 User Guide
 * (2011-06-17, section 10, "Register configuration sequence": 10.1 start up
 * codec, 10.5 power down to standby).  No code from the Linux es8328 driver
 * was used.
 *
 * Board wiring the values assume by default (LCKFB TaishanPi 3M, from the
 * board's device tree as Armbian carries it):
 *   LOUT1/ROUT1 -> headphone amplifier -> headphone jack; OUT2 unused.
 *   LINPUT1/LINPUT2 = onboard microphone, RINPUT1/RINPUT2 = headset
 *   microphone.  Capture takes the onboard microphone (LINPUT1) on both
 *   channels.
 *
 * Other boards say what they wire in the codec's _DSD (same UUID as the
 * jack-detect properties, es8388_jack.c), integers:
 *
 *   rockchip,output-route   bit 0: LOUT1/ROUT1, bit 1: LOUT2/ROUT2
 *                           (default 1)
 *   rockchip,input-select   1: LINPUT1/RINPUT1        (default)
 *                           2: LINPUT2/RINPUT2
 *                           3: LINPUT1 - RINPUT1, differential
 *                           4: LINPUT2 - RINPUT2, differential
 *
 * and REG_DWORD values OutputRoute and InputSelect in the device's "Device
 * Parameters" key override them (for trying a wiring without reflashing).
 * An out-of-range value is ignored.  What they change, datasheet section 6
 * (and mainline Linux sound/soc/codecs/es8328.c, which names the same bits):
 *
 *   reg 4  (0x04) DAC Power:   bit 5 LOUT1, bit 4 ROUT1, bit 3 LOUT2,
 *                              bit 2 ROUT2 (1 = on); bits 7:6 DAC L/R
 *                              power down.  OUT1 0x30, OUT2 0x0C, both 0x3C.
 *   reg 48/49 (0x30/0x31) LOUT2/ROUT2 volume: 0x1E = 0 dB, written only
 *                              when OUT2 is routed (else left at the reset
 *                              value 0x00, -45 dB).
 *   reg 10 (0x0A) ADC Control 2: LINSEL bits 7:6, RINSEL bits 5:4,
 *                              00 input 1, 01 input 2, 11 differential:
 *                              0x00, 0x50, 0xF0, 0xF0.
 *   reg 11 (0x0B) ADC Control 3: bit 7 DS, the differential pair
 *                              (0 LIN1-RIN1, 1 LIN2-RIN2), other bits at
 *                              their reset value 0x02: 0x02, 0x82; written
 *                              only for the differential inputs.
 *
 * With neither property nor override the writes are the TaishanPi 3M
 * sequence below, unchanged.
 *
 * NOT RUN ON HARDWARE.
 *
 * Copyright (c) 2026, Jiaxing Hu <gahing@gahingwoo.com>
 * SPDX-License-Identifier: MIT
 */

#include "driver.h"
#include <gpio.h>
#include <reshub.h>

#define ES8388_POOL_TAG     (ULONG) '8838'

typedef struct {
	UINT8 Reg;
	UINT8 Val;
	UINT16 DelayMs;     // after the write
	UINT8 Flags;        // ES8388_W_*
} ES8388_WRITE;

// Val is replaced from the routing (Es8388SaiRouteValue).
#define ES8388_W_ROUTED     0x01
// Written only when OUT2 is routed.
#define ES8388_W_IF_OUT2    0x02
// Written only for a differential input.
#define ES8388_W_IF_DIFF    0x04
#define ES8388_W_IF_CAPTURE_ALC 0x08
// Val is replaced by the headphone level (Es8388HeadphoneLevel).
#define ES8388_W_HP_LEVEL    0x10

static UCHAR Es8388HeadphoneLevel(_In_ PES8323_CONTEXT Device);

//
// User Guide 10.1, in its order, with these differences:
//   - reg 0 bit 7 (SCPReset) pulsed first, so every register not written
//     below is at its datasheet default;
//   - reg 4 = 0x30 (LOUT1/ROUT1 only), not 0x3C: OUT2 is not connected
//     (rockchip,output-route changes it, see above);
//   - reg 12 = 0x40: DATSEL 01 puts the left ADC (LINPUT1, the onboard
//     microphone) in both channels;
//   - reg 48/49 (LOUT2/ROUT2 volume) left at -45 dB unless OUT2 is routed;
//   - the unmutes of 10.3 and 10.2 (reg 25 = 0x32, reg 15 = 0x30) after the
//     DEM/STM power-up.
//
static const ES8388_WRITE Es8388SaiStartUp[] = {
	{ 0x00, 0x80, 0 },  // Chip Control 1: SCPReset
	{ 0x00, 0x00, 0 },
	{ 0x08, 0x00, 0 },  // Master Mode Control: MSC 0, slave
	{ 0x02, 0xF3, 0 },  // Chip Power: DEM, STM and DLLs held down
	{ 0x2B, 0x80, 0 },  // DAC Control 21: slrck, DAC and ADC share LRCK
	{ 0x00, 0x05, 0 },  // Chip Control 1: EnRef, VMIDSEL 50 kOhm
	{ 0x01, 0x40, 0 },  // Chip Control 2: analog and ibias up
	{ 0x03, 0x00, 0 },  // ADC Power: inputs, ADCs, mic bias up
	{ 0x04, 0x30, 0, ES8388_W_ROUTED },   // DAC Power: DACs, LOUT1 and ROUT1 up
	{ 0x0A, 0x00, 0, ES8388_W_ROUTED },   // ADC Control 2: LINPUT1, RINPUT1
	{ 0x0B, 0x02, 0, ES8388_W_ROUTED | ES8388_W_IF_DIFF },  // ADC Control 3: DS
	{ 0x09, 0x88, 0 },  // ADC Control 1: PGA +24 dB both channels
	{ 0x0C, 0x40, 0 },  // ADC Control 4: DATSEL 01, 24-bit, I2S
	{ 0x0D, 0x02, 0 },  // ADC Control 5: single speed, MCLK = 256 fs
	{ 0x10, 0x00, 0 },  // ADC Control 8: left ADC 0 dB
	{ 0x11, 0x00, 0 },  // ADC Control 9: right ADC 0 dB
	// Android headset tuning. Set limits and timing before enabling stereo ALC.
	{ ES8323_ADCCONTROL11, 0x50, 0, ES8388_W_IF_CAPTURE_ALC },
	{ ES8323_ADCCONTROL12, 0x32, 0, ES8388_W_IF_CAPTURE_ALC },
	{ ES8323_ADCCONTROL14, 0x41, 0, ES8388_W_IF_CAPTURE_ALC },
	{ ES8323_ADCCONTROL10, 0xF8, 0, ES8388_W_IF_CAPTURE_ALC },
	{ 0x17, 0x00, 0 },  // DAC Control 1: 24-bit, I2S
	{ 0x18, 0x02, 0 },  // DAC Control 2: single speed, MCLK = 256 fs
	{ 0x1A, 0x00, 0 },  // DAC Control 4: left DAC 0 dB
	{ 0x1B, 0x00, 0 },  // DAC Control 5: right DAC 0 dB
	{ 0x26, 0x00, 0 },  // DAC Control 16: mixer inputs LIN1/RIN1
	{ 0x27, 0xB8, 0 },  // DAC Control 17: left DAC to left mixer
	{ 0x28, 0x38, 0 },  // DAC Control 18 (default)
	{ 0x29, 0x38, 0 },  // DAC Control 19 (default)
	{ 0x2A, 0xB8, 0 },  // DAC Control 20: right DAC to right mixer
	{ 0x2E, 0x1E, 0, ES8388_W_HP_LEVEL },  // DAC Control 24: LOUT1 0 dB
	{ 0x2F, 0x1E, 0, ES8388_W_HP_LEVEL },  // DAC Control 25: ROUT1 0 dB
	{ 0x30, 0x1E, 0, ES8388_W_IF_OUT2 },  // DAC Control 26: LOUT2 0 dB
	{ 0x31, 0x1E, 0, ES8388_W_IF_OUT2 },  // DAC Control 27: ROUT2 0 dB
	{ 0x02, 0x00, 10 }, // Chip Power: DEM and STM up
	{ 0x19, 0x32, 0 },  // DAC Control 3: unmute, soft ramp
	{ 0x0F, 0x30, 0 },  // ADC Control 7: unmute, soft ramp
};

//
// User Guide 10.5.
//
static const ES8388_WRITE Es8388SaiStandby[] = {
	{ 0x0F, 0x34, 0 },  // ADC mute
	{ 0x19, 0x36, 0 },  // DAC mute
	{ 0x02, 0xF3, 0 },  // DEM and STM down
	{ 0x03, 0xFC, 0 },  // ADC, inputs, mic bias down
	{ 0x04, 0xC0, 0 },  // DACs down, outputs off
};

static void Es8388SaiDelayMs(ULONG ms) {
	LARGE_INTEGER interval;
	interval.QuadPart = -10000LL * ms;
	KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static BOOLEAN Es8388SaiInputIsDiff(ULONG input) {
	return input == ES8388_INPUT_DIFF1 || input == ES8388_INPUT_DIFF2;
}

// The value of a routed register (ES8388_W_ROUTED) for the board's wiring.
static UINT8 Es8388SaiRouteValue(_In_ PES8323_CONTEXT pDevice, UINT8 reg, UINT8 dflt) {
	switch (reg) {
	case 0x04: {
		UINT8 v = 0x00;                 // DACs up
		if (pDevice->OutputRoute & ES8388_ROUTE_OUT1) {
			v |= 0x30;                  // LOUT1, ROUT1
		}
		if (pDevice->OutputRoute & ES8388_ROUTE_OUT2) {
			v |= 0x0C;                  // LOUT2, ROUT2
		}
		return v;
	}
	case 0x0A:
		switch (pDevice->InputSelect) {
		case ES8388_INPUT_LIN2:  return 0x50;
		case ES8388_INPUT_DIFF1:
		case ES8388_INPUT_DIFF2: return 0xF0;
		default:                 return 0x00;
		}
	case 0x0B:
		return pDevice->InputSelect == ES8388_INPUT_DIFF2 ? 0x82 : 0x02;
	}
	return dflt;
}

static NTSTATUS Es8388SaiWriteTable(
	_In_ PES8323_CONTEXT pDevice,
	_In_reads_(count) const ES8388_WRITE* table,
	_In_ ULONG count
) {
	for (ULONG i = 0; i < count; i++) {
		UINT8 val = table[i].Val;

		if ((table[i].Flags & ES8388_W_IF_OUT2) && !(pDevice->OutputRoute & ES8388_ROUTE_OUT2)) {
			continue;
		}
		if ((table[i].Flags & ES8388_W_IF_DIFF) && !Es8388SaiInputIsDiff(pDevice->InputSelect)) {
			continue;
		}
		if ((table[i].Flags & ES8388_W_IF_CAPTURE_ALC) && !pDevice->CaptureAlc) {
			continue;
		}
		if (table[i].Flags & ES8388_W_ROUTED) {
			val = Es8388SaiRouteValue(pDevice, table[i].Reg, val);
		}
		if (table[i].Flags & ES8388_W_HP_LEVEL) {
			val = Es8388HeadphoneLevel(pDevice);
			pDevice->HeadphoneLevel = val;
		}

		NTSTATUS status = es8323_reg_write(pDevice, table[i].Reg, val);
		if (!NT_SUCCESS(status)) {
			DbgPrint("es8323: ES8388 write reg 0x%02x = 0x%02x failed 0x%x\n",
				table[i].Reg, val, status);
			pDevice->InitFailedReg = table[i].Reg;
			return status;
		}
		if (table[i].DelayMs) {
			Es8388SaiDelayMs(table[i].DelayMs);
		}
	}
	return STATUS_SUCCESS;
}

BOOLEAN Es8388SaiIsBound(_In_ WDFDEVICE FxDevice) {
	WDFMEMORY memory = NULL;
	size_t size = 0;
	BOOLEAN found = FALSE;

	NTSTATUS status = WdfDeviceAllocAndQueryProperty(FxDevice,
		DevicePropertyHardwareID, NonPagedPoolNx, WDF_NO_OBJECT_ATTRIBUTES, &memory);
	if (!NT_SUCCESS(status)) {
		return FALSE;
	}

	PWCHAR ids = (PWCHAR)WdfMemoryGetBuffer(memory, &size);
	size_t chars = size / sizeof(WCHAR);

	// A REG_MULTI_SZ: strings back to back, an empty string at the end.
	for (size_t i = 0; i < chars && ids[i] != L'\0'; ) {
		size_t len = 0;
		while (i + len < chars && ids[i + len] != L'\0') {
			len++;
		}
		for (size_t j = 0; j + 8 <= len; j++) {
			if (RtlCompareMemory(&ids[i + j], L"RKCP8388", 8 * sizeof(WCHAR)) == 8 * sizeof(WCHAR)) {
				found = TRUE;
				break;
			}
		}
		if (found) {
			break;
		}
		i += len + 1;
	}

	WdfObjectDelete(memory);
	return found;
}

NTSTATUS Es8388SaiOpenAmpGpio(_In_ PES8323_CONTEXT pDevice) {
	WDF_OBJECT_ATTRIBUTES attributes;
	WDF_IO_TARGET_OPEN_PARAMS openParams;
	UNICODE_STRING path;
	WCHAR pathBuffer[RESOURCE_HUB_PATH_SIZE];
	NTSTATUS status;

	if (!pDevice->HasAmpGpio) {
		return STATUS_SUCCESS;
	}

	WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
	attributes.ParentObject = pDevice->FxDevice;

	status = WdfIoTargetCreate(pDevice->FxDevice, &attributes, &pDevice->AmpGpioTarget);
	if (!NT_SUCCESS(status)) {
		pDevice->AmpGpioTarget = NULL;
		return status;
	}

	RtlInitEmptyUnicodeString(&path, pathBuffer, sizeof(pathBuffer));
	status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path,
		pDevice->AmpGpioResHubId.LowPart, pDevice->AmpGpioResHubId.HighPart);
	if (!NT_SUCCESS(status)) {
		goto fail;
	}

	WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, &path, GENERIC_WRITE);
	openParams.ShareAccess = 0;
	openParams.CreateDisposition = FILE_OPEN;
	openParams.FileAttributes = FILE_ATTRIBUTE_NORMAL;

	status = WdfIoTargetOpen(pDevice->AmpGpioTarget, &openParams);
	if (!NT_SUCCESS(status)) {
		goto fail;
	}
	pDevice->AmpOpenStatus = STATUS_SUCCESS;
	return STATUS_SUCCESS;

fail:
	pDevice->AmpOpenStatus = status;
	DbgPrint("es8323: cannot open the amplifier GPIO: 0x%x\n", status);
	WdfObjectDelete(pDevice->AmpGpioTarget);
	pDevice->AmpGpioTarget = NULL;
	return status;
}

VOID Es8388SaiCloseAmpGpio(_In_ PES8323_CONTEXT pDevice) {
	if (pDevice->AmpGpioTarget) {
		WdfIoTargetClose(pDevice->AmpGpioTarget);
		WdfObjectDelete(pDevice->AmpGpioTarget);
		pDevice->AmpGpioTarget = NULL;
	}
}

NTSTATUS Es8388SaiSetAmp(_In_ PES8323_CONTEXT pDevice, BOOLEAN on) {
	WDF_MEMORY_DESCRIPTOR inDesc;
	WDF_MEMORY_DESCRIPTOR outDesc;
	UCHAR value = on ? 1 : 0;
	UCHAR readBack = 0;

	if (!pDevice->AmpGpioTarget) {
		return STATUS_SUCCESS;
	}

	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &value, sizeof(value));
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, &readBack, sizeof(readBack));

	NTSTATUS status = WdfIoTargetSendIoctlSynchronously(pDevice->AmpGpioTarget, NULL,
		IOCTL_GPIO_WRITE_PINS, &inDesc, &outDesc, NULL, NULL);
	if (!NT_SUCCESS(status)) {
		DbgPrint("es8323: amplifier GPIO write %u failed 0x%x\n", value, status);
	}
	pDevice->AmpWriteStatus = status;
	pDevice->AmpWriteValue = value;
	return status;
}

static ULONG Es8388SaiRegDword(WDFKEY key, PCWSTR name, ULONG dflt) {
	UNICODE_STRING us;
	ULONG v;

	RtlInitUnicodeString(&us, name);
	if (key && NT_SUCCESS(WdfRegistryQueryULong(key, &us, &v))) {
		return v;
	}
	return dflt;
}

static BOOLEAN Es8388SaiRouteValid(ULONG route) {
	return route != 0 && (route & ~(ULONG)ES8388_ROUTE_ALL) == 0;
}

static BOOLEAN Es8388SaiInputValid(ULONG input) {
	return input >= ES8388_INPUT_LIN1 && input <= ES8388_INPUT_DIFF2;
}

//
// From OnPrepareHardware, after Es8388JackSelectGpios has read the _DSD:
// the default (TaishanPi 3M), then the firmware's properties, then the
// registry overrides.
//
VOID Es8388SaiSelectRoute(_In_ PES8323_CONTEXT pDevice) {
	WDFKEY key = NULL;
	ULONG v;

	pDevice->OutputRoute = ES8388_ROUTE_OUT1;
	pDevice->InputSelect = ES8388_INPUT_LIN1;

	if (Es8388SaiRouteValid(pDevice->DsdOutputRoute)) {
		pDevice->OutputRoute = pDevice->DsdOutputRoute;
	}
	if (Es8388SaiInputValid(pDevice->DsdInputSelect)) {
		pDevice->InputSelect = pDevice->DsdInputSelect;
	}

	if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(pDevice->FxDevice, PLUGPLAY_REGKEY_DEVICE,
		KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
		key = NULL;
	}
	v = Es8388SaiRegDword(key, L"OutputRoute", 0);
	if (Es8388SaiRouteValid(v)) {
		pDevice->OutputRoute = v;
	}
	v = Es8388SaiRegDword(key, L"InputSelect", 0);
	if (Es8388SaiInputValid(v)) {
		pDevice->InputSelect = v;
	}
	pDevice->CaptureAlc = pDevice->InputSelect == ES8388_INPUT_DIFF1 &&
		Es8388SaiRegDword(key, L"CaptureAlc", 1) != 0;
	if (key) {
		WdfRegistryClose(key);
	}
}

// AW87391 tuning used by the Vita Pro's ROCKNIX board driver.
static NTSTATUS Es8388SpeakerWrite(WDFIOTARGET Target, UCHAR Register, UCHAR Value)
{
	UCHAR bytes[] = {Register, Value};
	WDF_REQUEST_SEND_OPTIONS options;
	WDF_MEMORY_DESCRIPTOR data;
	ULONG_PTR written = 0;
	WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&data, bytes, sizeof(bytes));
	WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_TIMEOUT);
	WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_MS(100));
	NTSTATUS status = WdfIoTargetSendWriteSynchronously(Target, NULL, &data, NULL, &options, &written);
	return NT_SUCCESS(status) && written != sizeof(bytes) ? STATUS_DEVICE_PROTOCOL_ERROR : status;
}

VOID Es8388CloseSpeakers(_In_ PES8323_CONTEXT Device)
{
	Device->SpeakersReady = FALSE;
	Device->SpeakersOn = FALSE;
	for (ULONG channel = 0; channel < ARRAYSIZE(Device->SpeakerTarget); ++channel) {
		WDFIOTARGET target = Device->SpeakerTarget[channel];
		if (target != NULL) {
			WdfIoTargetClose(target);
			WdfObjectDelete(target);
			Device->SpeakerTarget[channel] = NULL;
		}
	}
}

VOID Es8388OpenSpeakers(_In_ PES8323_CONTEXT Device)
{
	for (ULONG channel = 0; channel < ARRAYSIZE(Device->SpeakerTarget); ++channel) {
		WDF_IO_TARGET_OPEN_PARAMS open;
		WDF_OBJECT_ATTRIBUTES attributes;
		DECLARE_UNICODE_STRING_SIZE(path, RESOURCE_HUB_PATH_SIZE);
		LARGE_INTEGER id = Device->SpeakerId[channel];
		NTSTATUS status = RESOURCE_HUB_CREATE_PATH_FROM_ID(&path, id.LowPart, id.HighPart);
		if (NT_SUCCESS(status)) {
			WDF_OBJECT_ATTRIBUTES_INIT(&attributes);
			attributes.ParentObject = Device->FxDevice;
			status = WdfIoTargetCreate(Device->FxDevice, &attributes, &Device->SpeakerTarget[channel]);
		}
		if (NT_SUCCESS(status)) {
			WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&open, &path, GENERIC_READ | GENERIC_WRITE);
			status = WdfIoTargetOpen(Device->SpeakerTarget[channel], &open);
			if (!NT_SUCCESS(status)) {
				WdfObjectDelete(Device->SpeakerTarget[channel]);
				Device->SpeakerTarget[channel] = NULL;
			} else {
				status = Es8388SpeakerWrite(Device->SpeakerTarget[channel], 0x01, 0x00);
			}
		}
		if (!NT_SUCCESS(status)) {
			DbgPrint("es8323: speaker %lu unavailable (0x%x)\n", channel, status);
			Es8388CloseSpeakers(Device);
			return;
		}
	}
	Device->SpeakersReady = TRUE;
	Device->OutputRoute |= ES8388_ROUTE_OUT2;
}

//
// LOUT2/ROUT2 level for the speakers. Normal is 0x1B (-4.5 dB, the level
// Android's HAL uses); with the REG_DWORD "SpeakerBoost" = 1 in the device's
// "Device Parameters" key it is 0x1E (0 dB). The user found the normal level
// right for video and wanted the louder one kept as a boost (November 30,
// 2026). VitaControl's "Speaker boost" switch writes the value; the driver
// looks every 2 s while the codec is up (Es8388SpeakerBoostPoll).
//
#define ES8388_SPEAKER_NORMAL 0x1B
#define ES8388_SPEAKER_BOOST  0x1E

static UCHAR Es8388SpeakerLevel(_In_ PES8323_CONTEXT Device)
{
	WDFKEY key = NULL;
	ULONG boost;

	if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device->FxDevice, PLUGPLAY_REGKEY_DEVICE,
		KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
		return ES8388_SPEAKER_NORMAL;
	}
	boost = Es8388SaiRegDword(key, L"SpeakerBoost", 0);
	Device->SpeakerIdleOffMs = Es8388SaiRegDword(key, L"SpeakerIdleOffMs", 5000);
	WdfRegistryClose(key);
	return boost == 1 ? ES8388_SPEAKER_BOOST : ES8388_SPEAKER_NORMAL;
}

//
// LOUT1/ROUT1 level for the headphones (1.0.0.20). On the Vita Pro (the
// board with the AW87391 pair) it is 0x11 (-19.5 dB): at 0 dB the headphone
// amplifier was far too loud, and the user's comfortable level was Windows
// volume 28 %, measured -19.3 dB. With the REG_DWORD "HeadphoneBoost" = 1 in
// the device's "Device Parameters" key it is 0x1E (0 dB), the level up to
// 1.0.0.19. VitaControl's "Headphone boost" switch writes the value after a
// warning. Other boards keep 0 dB.
//
#define ES8388_HEADPHONE_NORMAL 0x11
#define ES8388_HEADPHONE_BOOST  0x1E

static UCHAR Es8388HeadphoneLevel(_In_ PES8323_CONTEXT Device)
{
	WDFKEY key = NULL;
	ULONG boost;

	if (!Device->DsdAw87391Pair) {
		return ES8388_HEADPHONE_BOOST;
	}
	if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(Device->FxDevice, PLUGPLAY_REGKEY_DEVICE,
		KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key))) {
		return ES8388_HEADPHONE_NORMAL;
	}
	boost = Es8388SaiRegDword(key, L"HeadphoneBoost", 0);
	WdfRegistryClose(key);
	return boost == 1 ? ES8388_HEADPHONE_BOOST : ES8388_HEADPHONE_NORMAL;
}

// From the 2 s work item, PASSIVE_LEVEL: follow a change of "HeadphoneBoost".
VOID Es8388HeadphoneBoostPoll(_In_ PES8323_CONTEXT Device)
{
	UCHAR level;

	if (!Device->DsdAw87391Pair || !NT_SUCCESS(Device->InitStatus)) {
		return;
	}
	level = Es8388HeadphoneLevel(Device);
	if (level == Device->HeadphoneLevel) {
		return;
	}
	if (NT_SUCCESS(es8323_reg_write(Device, 0x2E, level)) &&
		NT_SUCCESS(es8323_reg_write(Device, 0x2F, level))) {
		Device->HeadphoneLevel = level;
	}
}

// From the 2 s work item, PASSIVE_LEVEL: follow a change of "SpeakerBoost"
// while the speakers play.
VOID Es8388SpeakerBoostPoll(_In_ PES8323_CONTEXT Device)
{
	UCHAR level;

	if (!Device->SpeakersReady || !Device->SpeakersOn) {
		return;
	}
	level = Es8388SpeakerLevel(Device);
	if (level == Device->SpeakerLevel || Device->SpeakersIdle) {
		// Idle: the outputs stay muted; the wake-up writes the level.
		return;
	}
	if (NT_SUCCESS(es8323_reg_write(Device, 0x30, level)) &&
		NT_SUCCESS(es8323_reg_write(Device, 0x31, level))) {
		Device->SpeakerLevel = level;
	}
	// The jack may have switched to headphones meanwhile, or the idle gate
	// shut the amplifiers down: their mute wins.
	if (!Device->SpeakersOn || Device->SpeakersIdle) {
		(void)es8323_reg_write(Device, 0x30, 0x00);
		(void)es8323_reg_write(Device, 0x31, 0x00);
	}
}

static VOID Es8388SetSpeakersLocked(_In_ PES8323_CONTEXT Device, BOOLEAN Enable)
{
	// AW87391 regs 0x02-0x05 (datasheet V1.2): charge pump OVP 8.5 V; PA gain
	// 18 dB (0x02, chip default; ROCKNIX used 0x00 = 12 dB, too quiet); AGC1
	// on, AGC2 limit 1.2 W at 8 ohm (0x47, chip default); AGC2 timing default.
	static const UCHAR setup[] = {0x08, 0x02, 0x47, 0x4e};
	NTSTATUS status = STATUS_SUCCESS;

	if (!Device->SpeakersReady || (Enable && Device->SpeakersOn && !Device->SpeakersIdle)) {
		return;
	}

	// Mute the line outputs before switching the class-D amplifiers.
	NTSTATUS leftMute = es8323_reg_write(Device, 0x30, 0x00);
	NTSTATUS rightMute = es8323_reg_write(Device, 0x31, 0x00);
	if (Enable && NT_SUCCESS(leftMute) && NT_SUCCESS(rightMute) && NT_SUCCESS(Device->InitStatus)) {
		for (ULONG channel = 0; channel < ARRAYSIZE(Device->SpeakerTarget) && NT_SUCCESS(status); ++channel) {
			WDFIOTARGET target = Device->SpeakerTarget[channel];
			for (ULONG i = 0; i < ARRAYSIZE(setup) && NT_SUCCESS(status); ++i) {
				status = Es8388SpeakerWrite(target, (UCHAR)(0x02 + i), setup[i]);
			}
			if (NT_SUCCESS(status)) {
				status = Es8388SpeakerWrite(target, 0x01, 0x3f);
			}
		}
		// The amps add 18 dB; the codec's level is Es8388SpeakerLevel's.
		// 1.0.0.18: a wake-up from the idle gate happens with sound already
		// playing, and the jump from the mute to the level right after the
		// enable was a pop (the user, December 1, 2026). Let the amplifiers
		// start on the muted outputs, then step the level up: about 50 ms.
		UCHAR level = Es8388SpeakerLevel(Device);
		if (NT_SUCCESS(status)) {
			Es8388SaiDelayMs(25);
		}
		for (UCHAR step = 3; NT_SUCCESS(status) && step < level; step = (UCHAR)(step + 3)) {
			status = es8323_reg_write(Device, 0x30, step);
			if (NT_SUCCESS(status)) {
				status = es8323_reg_write(Device, 0x31, step);
			}
			Es8388SaiDelayMs(2);
		}
		if (NT_SUCCESS(status)) {
			status = es8323_reg_write(Device, 0x30, level);
		}
		if (NT_SUCCESS(status)) {
			status = es8323_reg_write(Device, 0x31, level);
		}
		if (NT_SUCCESS(status)) {
			Device->SpeakerLevel = level;
			Device->SpeakersOn = TRUE;
			Device->SpeakersIdle = FALSE;
			if (InterlockedCompareExchange(&Device->StreamActive, 0, 0) == 0) {
				// Nothing plays: the idle time counts from now.
				Device->StreamStopTime.QuadPart = (LONGLONG)KeQueryInterruptTime();
			}
			return;
		}
		(void)es8323_reg_write(Device, 0x30, 0x00);
		(void)es8323_reg_write(Device, 0x31, 0x00);
		DbgPrint("es8323: failed to enable the Vita Pro speakers (0x%x)\n", status);
	}

	for (ULONG channel = 0; channel < ARRAYSIZE(Device->SpeakerTarget); ++channel) {
		status = Es8388SpeakerWrite(Device->SpeakerTarget[channel], 0x01, 0x00);
		if (!NT_SUCCESS(status)) {
			DbgPrint("es8323: speaker %lu mute failed (0x%x)\n", channel, status);
		}
	}
	Device->SpeakersOn = FALSE;
	Device->SpeakersIdle = FALSE;
}

VOID Es8388SetSpeakers(_In_ PES8323_CONTEXT Device, BOOLEAN Enable)
{
	KeWaitForSingleObject(&Device->SpeakerLock, Executive, KernelMode, FALSE, NULL);
	Es8388SetSpeakersLocked(Device, Enable);
	KeReleaseMutex(&Device->SpeakerLock, FALSE);
}

//
// The idle gate (1.0.0.17). The AW87391 pair used to stay enabled for as
// long as the speakers were the route, playing or not: a faint hiss and
// their quiescent current all day (the user, December 1, 2026: "speaker
// amps sound always powered on"). csaudiork3x tells the CsAudio callback
// when its output stream starts and stops (es8388_jack.c keeps
// StreamActive and StreamStopTime); here, at PASSIVE_LEVEL from the jack
// work item (a start) and the 2 s work item (the time-out), the amplifiers
// are shut down SpeakerIdleOffMs after the last stop and brought back on
// the next start. SpeakersOn is left alone: the route is still the
// speakers and the jack report must not change. "SpeakerIdleOffMs" = 0 in
// Device Parameters keeps them on as before.
//
VOID Es8388SpeakerIdleApply(_In_ PES8323_CONTEXT Device)
{
	BOOLEAN active;

	if (!Device->SpeakersReady) {
		return;
	}
	KeWaitForSingleObject(&Device->SpeakerLock, Executive, KernelMode, FALSE, NULL);
	active = InterlockedCompareExchange(&Device->StreamActive, 0, 0) != 0;
	if (Device->SpeakersOn && Device->SpeakersIdle && (active || Device->SpeakerIdleOffMs == 0)) {
		// Es8388SetSpeakersLocked runs the whole enable sequence again.
		Es8388SetSpeakersLocked(Device, TRUE);
		if (!Device->SpeakersIdle) {
			Device->SpeakerIdleWakes++;
		}
	} else if (Device->SpeakersOn && !Device->SpeakersIdle && !active && Device->SpeakerIdleOffMs != 0) {
		ULONGLONG idle = KeQueryInterruptTime() - (ULONGLONG)Device->StreamStopTime.QuadPart;
		if (idle >= (ULONGLONG)Device->SpeakerIdleOffMs * 10000ULL) {
			(void)es8323_reg_write(Device, 0x30, 0x00);
			(void)es8323_reg_write(Device, 0x31, 0x00);
			for (ULONG channel = 0; channel < ARRAYSIZE(Device->SpeakerTarget); ++channel) {
				(void)Es8388SpeakerWrite(Device->SpeakerTarget[channel], 0x01, 0x00);
			}
			// A stream that started during the writes is picked up by the
			// work item its start queued, which waits on SpeakerLock.
			Device->SpeakersIdle = TRUE;
			Device->SpeakerIdleOffs++;
		}
	}
	KeReleaseMutex(&Device->SpeakerLock, FALSE);
}

NTSTATUS Es8388SaiPowerUp(_In_ PES8323_CONTEXT pDevice) {
	pDevice->InitFailedReg = 0xFFFFFFFF;
	NTSTATUS status = Es8388SaiWriteTable(pDevice, Es8388SaiStartUp, ARRAYSIZE(Es8388SaiStartUp));
	pDevice->InitStatus = status;
	if (!NT_SUCCESS(status)) {
		return status;
	}

	if (pDevice->SpeakersReady) {
		// The debounced jack state will select speakers or headphones.
		Es8388SetSpeakers(pDevice, FALSE);
	} else {
		Es8388SaiSetAmp(pDevice, TRUE);
	}
	return STATUS_SUCCESS;
}

VOID Es8388SaiPowerDown(_In_ PES8323_CONTEXT pDevice) {
	// Switch off amplifiers before taking down the codec outputs.
	Es8388SetSpeakers(pDevice, FALSE);
	Es8388SaiSetAmp(pDevice, FALSE);
	Es8388SaiWriteTable(pDevice, Es8388SaiStandby, ARRAYSIZE(Es8388SaiStandby));
}
