// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RMI_MAX_CONTACTS 10
#define RMI_REPORT_MAX_X 1079
#define RMI_REPORT_MAX_Y 1919

typedef struct {
    uint8_t Id;
    uint16_t X;
    uint16_t Y;
} RMI_POINT;

typedef bool (*RMI_READ)(void *Context, uint16_t Register, uint8_t *Data, size_t Size);
typedef bool (*RMI_WRITE)(void *Context, uint16_t Register, uint8_t Value);

typedef struct {
    uint16_t StatusRegister;
    uint16_t DataRegister;
    uint16_t MaxX;
    uint16_t MaxY;
    uint16_t ObjectOffset;
    uint8_t StatusSize;
    uint8_t Slots;
} RMI_SENSOR;

bool RmiConfigure(RMI_READ Read, RMI_WRITE Write, void *Context, RMI_SENSOR *Sensor);
bool RmiReadContacts(RMI_READ Read, void *Context, const RMI_SENSOR *Sensor,
                     RMI_POINT Points[RMI_MAX_CONTACTS], unsigned int *Count);
