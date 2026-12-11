// SPDX-License-Identifier: BSD-2-Clause-Patent

#ifndef VITA_USB_PORT_H
#define VITA_USB_PORT_H

#define VITA_USB_PORT_VARIABLE_NAME  L"VitaProUsbCPort"
#define VITA_USB_PORT_STOP_NAME      L"VitaProUsbCPortStop"
#define VITA_USB_PORT_VARIABLE_GUID  { 0x3cd950e1, 0x0d53, 0x49d8, { 0xab, 0x2c, 0xe8, 0x61, 0x4b, 0x15, 0x79, 0xcf } }
#define VITA_USB_PORT_VERSION        1U

#define VITA_USB_PORT_UNAVAILABLE  0U
#define VITA_USB_PORT_SINK         1U
#define VITA_USB_PORT_WAIT_RD      2U
#define VITA_USB_PORT_QUALIFY      3U
#define VITA_USB_PORT_VERIFY       4U
#define VITA_USB_PORT_SOURCE       5U

#define VITA_USB_PORT_OK            0U
#define VITA_USB_PORT_CC_CHANGED    1U
#define VITA_USB_PORT_VBUS_LOST     2U
#define VITA_USB_PORT_WATCHDOG      3U
#define VITA_USB_PORT_IO_ERROR      4U
#define VITA_USB_PORT_EXTERNAL_VBUS 5U
#define VITA_USB_PORT_WRONG_CC      6U
#define VITA_USB_PORT_STOPPED       7U
#define VITA_USB_PORT_BOOST_FAULT   8U

typedef struct {
  unsigned int    Version;
  unsigned int    State;
  unsigned int    Reason;
  unsigned int    BootCc;
  unsigned int    Refreshes;
} VITA_USB_PORT_STATUS;

// A second name for the same port, read by a driver that can poll every
// few milliseconds. Reading it is what turns USB Power Delivery on: a
// source resets the link when its messages go unanswered for 30 ms, so
// the firmware only listens for them while it is polled this way.
#define VITA_USB_PD_VARIABLE_NAME  L"VitaProUsbCPortPd"
#define VITA_USB_PD_VERSION        2U

// States only this name reports. Poll fast (VITA_USB_PD_POLL_MS) in both.
#define VITA_USB_PORT_PD_WAIT  6U   // a charger is attached, listening for its offer
#define VITA_USB_PORT_PD_SINK  7U   // a Power Delivery contract is in force
#define VITA_USB_PD_POLL_MS    3U

#define VITA_USB_PD_FLAG_DATA_HOST  0x1U   // the partner made this end the USB host
#define VITA_USB_PD_FLAG_FLIPPED    0x2U   // signalling is on CC2
// DisplayPort Alt Mode, entered by the firmware as the 5 V source
// (UsbPdDpSrc.h). While DP_LIVE is set, poll fast: the port controller
// acknowledges the partner's next message only after the last was read.
#define VITA_USB_PD_FLAG_DP_LIVE    0x4U   // answering the partner
#define VITA_USB_PD_FLAG_DP         0x8U   // the partner is in DisplayPort mode
#define VITA_USB_PD_FLAG_DP_HPD     0x10U  // and has a monitor (HPD high)
#define VITA_USB_PD_FLAG_DP_STEP(f) (((f) >> 8) & 0xFU)   // PD_DP_STEP reached

typedef struct {
  unsigned int    Version;
  unsigned int    State;
  unsigned int    Reason;
  unsigned int    BootCc;
  unsigned int    Refreshes;
  unsigned int    PdState;       // PD_STATE in UsbPd.h
  unsigned int    Millivolts;    // contract; 0 without one
  unsigned int    Milliamps;
  unsigned int    Flags;
  unsigned int    CapsSeen;
  unsigned int    Contracts;
  unsigned int    HardResets;
  unsigned int    TxFailures;
  unsigned int    BusErrors;
} VITA_USB_PD_STATUS;

#endif
