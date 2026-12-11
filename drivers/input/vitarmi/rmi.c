// SPDX-License-Identifier: GPL-2.0-only
#include "rmi.h"

enum {
    PDT_START = 0xe9,
    PDT_END = 0x05,
    PDT_ENTRY_SIZE = 6,
    PDT_PAGES = 16,
    F01 = 0x01,
    F12 = 0x12,
    F01_FLASH_PROGRAMMING = 0x40,
    F01_UNCONFIGURED = 0x80,
    F01_CONFIGURED = 0x80,
    F01_NO_SLEEP = 0x04,
    F01_SLEEP_MASK = 0x03,
    F12_DESCRIPTORS_PRESENT = 0x01,
    F12_FINGER = 0x01,
    F12_GLOVED_FINGER = 0x06,
    F12_OBJECT_BYTES = 8,
    MAX_PRESENCE_BYTES = 35,
    MAX_DESCRIPTOR_BYTES = 256,
    MAX_STATUS_BYTES = 16
};

typedef struct {
    uint16_t Query;
    uint16_t Control;
    uint16_t Data;
} RMI_FUNCTION;

typedef struct {
    unsigned int Index;
    unsigned int Size;
    unsigned int ByteOffset;
    unsigned int FirstSubpackets;
    unsigned int Subpackets;
} RMI_PACKET_REGISTER;

static uint16_t ReadLe16(const uint8_t *Bytes)
{
    return (uint16_t)(Bytes[0] | ((unsigned int)Bytes[1] << 8));
}

// RMI packet registers are addressed by ordinal, even when their payload
// occupies several bytes. Each structure entry has a size followed by a
// continuation-encoded subpacket bitmap.
static bool FindPacketRegister(RMI_READ Read, void *Context, uint16_t Address,
                               unsigned int Number, RMI_PACKET_REGISTER *Result)
{
    uint8_t presence[MAX_PRESENCE_BYTES];
    uint8_t structure[MAX_DESCRIPTOR_BYTES];
    uint8_t presenceSize;
    unsigned int structureSize;
    unsigned int start;
    unsigned int offset = 0;
    unsigned int index = 0;
    unsigned int byteOffset = 0;

    if (!Read(Context, Address, &presenceSize, 1) ||
        presenceSize < 2 || presenceSize > sizeof(presence) ||
        !Read(Context, (uint16_t)(Address + 1), presence, presenceSize)) {
        return false;
    }

    start = presence[0] == 0 ? 3u : 1u;
    if (start >= presenceSize) {
        return false;
    }
    structureSize = start == 3 ? ReadLe16(presence + 1) : presence[0];
    if (structureSize == 0 || structureSize > sizeof(structure) ||
        !Read(Context, (uint16_t)(Address + 2), structure, structureSize)) {
        return false;
    }

    for (unsigned int n = 0; n <= Number; ++n) {
        unsigned int size;
        unsigned int subpackets = 0;
        uint8_t map;

        if (start + n / 8 >= presenceSize) {
            return false;
        }
        if ((presence[start + n / 8] & (1u << (n % 8))) == 0) {
            continue;
        }
        if (offset >= structureSize) {
            return false;
        }

        size = structure[offset++];
        if (size == 0) {
            if (structureSize - offset < 2) {
                return false;
            }
            size = ReadLe16(structure + offset);
            offset += 2;
        }
        if (size == 0) {
            // Support bounded lengths with the 32-bit size encoding.
            if (structureSize - offset < 4 ||
                structure[offset + 2] != 0 || structure[offset + 3] != 0) {
                return false;
            }
            size = ReadLe16(structure + offset);
            offset += 4;
        }
        if (size == 0 || offset >= structureSize) {
            return false;
        }

        Result->FirstSubpackets = structure[offset] & 0x7fu;
        do {
            if (offset >= structureSize) {
                return false;
            }
            map = structure[offset++];
            for (unsigned int bit = 0; bit < 7; ++bit) {
                subpackets += ((unsigned int)map >> bit) & 1u;
            }
        } while ((map & 0x80u) != 0);

        if (n == Number) {
            Result->Index = index;
            Result->Size = size;
            Result->ByteOffset = byteOffset;
            Result->Subpackets = subpackets;
            return true;
        }
        ++index;
        byteOffset += size;
    }
    return false;
}

bool RmiConfigure(RMI_READ Read, RMI_WRITE Write, void *Context, RMI_SENSOR *Sensor)
{
    RMI_FUNCTION f01 = {0};
    RMI_FUNCTION f12 = {0};
    RMI_PACKET_REGISTER tuning;
    RMI_PACKET_REGISTER objects;
    unsigned int interruptCount = 0;
    unsigned int emptyPages = 0;
    uint8_t bytes[MAX_STATUS_BYTES];
    uint8_t flags;
    uint16_t maxX;
    uint16_t maxY;

    for (unsigned int page = 0; page < PDT_PAGES && emptyPages < 2; ++page) {
        bool empty = true;
        for (int offset = PDT_START; offset >= PDT_END; offset -= PDT_ENTRY_SIZE) {
            uint8_t entry[PDT_ENTRY_SIZE];
            RMI_FUNCTION *function;

            if (!Read(Context, (uint16_t)((page << 8) | (unsigned int)offset), entry, sizeof(entry))) {
                return false;
            }
            if (entry[5] == 0 || entry[5] == 0xff) {
                break;
            }
            empty = false;
            interruptCount += entry[4] & 7u;
            function = entry[5] == F01 ? &f01 : entry[5] == F12 ? &f12 : NULL;
            if (function != NULL) {
                function->Query = (uint16_t)((page << 8) | entry[0]);
                function->Control = (uint16_t)((page << 8) | entry[2]);
                function->Data = (uint16_t)((page << 8) | entry[3]);
            }
        }
        emptyPages = empty ? emptyPages + 1 : 0;
    }

    const unsigned int statusSize = 1u + (interruptCount + 7u) / 8u;
    if (f01.Control == 0 || f01.Data == 0 || f12.Query == 0 || f12.Data == 0 ||
        statusSize > sizeof(bytes) ||
        !Read(Context, f01.Data, bytes, statusSize) ||
        (bytes[0] & F01_FLASH_PROGRAMMING) != 0 ||
        !Read(Context, f12.Query, &flags, 1) ||
        (flags & F12_DESCRIPTORS_PRESENT) == 0 ||
        !FindPacketRegister(Read, Context, (uint16_t)(f12.Query + 4), 8, &tuning) ||
        tuning.Size < 4 || tuning.Size > sizeof(bytes) ||
        (tuning.FirstSubpackets & 1u) == 0 ||
        !Read(Context, (uint16_t)(f12.Control + tuning.Index), bytes, tuning.Size)) {
        return false;
    }
    maxX = ReadLe16(bytes);
    maxY = ReadLe16(bytes + 2);
    if (maxX == 0 || maxY == 0 ||
        !FindPacketRegister(Read, Context, (uint16_t)(f12.Query + 7), 1, &objects) ||
        objects.Subpackets == 0 || objects.Subpackets > RMI_MAX_CONTACTS ||
        objects.Size != objects.Subpackets * F12_OBJECT_BYTES ||
        objects.ByteOffset + objects.Size > MAX_DESCRIPTOR_BYTES ||
        !Read(Context, f01.Control, &flags, 1) ||
        !Write(Context, f01.Control,
               (uint8_t)((flags & ~F01_SLEEP_MASK) | F01_NO_SLEEP | F01_CONFIGURED))) {
        return false;
    }

    Sensor->StatusRegister = f01.Data;
    Sensor->StatusSize = (uint8_t)statusSize;
    Sensor->DataRegister = f12.Data;
    Sensor->ObjectOffset = (uint16_t)objects.ByteOffset;
    Sensor->MaxX = maxX;
    Sensor->MaxY = maxY;
    Sensor->Slots = (uint8_t)objects.Subpackets;
    return true;
}

bool RmiReadContacts(RMI_READ Read, void *Context, const RMI_SENSOR *Sensor,
                     RMI_POINT Points[RMI_MAX_CONTACTS], unsigned int *Count)
{
    uint8_t status[MAX_STATUS_BYTES];
    uint8_t data[MAX_DESCRIPTOR_BYTES];

    *Count = 0;
    if (!Read(Context, Sensor->StatusRegister, status, Sensor->StatusSize) ||
        (status[0] & (F01_FLASH_PROGRAMMING | F01_UNCONFIGURED)) != 0 ||
        !Read(Context, Sensor->DataRegister, data,
              Sensor->ObjectOffset + (size_t)Sensor->Slots * F12_OBJECT_BYTES)) {
        return false;
    }

    for (unsigned int slot = 0; slot < Sensor->Slots; ++slot) {
        const uint8_t *object = data + Sensor->ObjectOffset + slot * F12_OBJECT_BYTES;
        // Finger and gloved finger. Ignore palm, pen and unclassified objects.
        if (object[0] != F12_FINGER && object[0] != F12_GLOVED_FINGER) {
            continue;
        }
        unsigned int x = ReadLe16(object + 1);
        unsigned int y = ReadLe16(object + 3);
        x = x > Sensor->MaxX ? Sensor->MaxX : x;
        y = y > Sensor->MaxY ? Sensor->MaxY : y;
        Points[*Count].Id = (uint8_t)slot;
        Points[*Count].X = (uint16_t)(x * RMI_REPORT_MAX_X / Sensor->MaxX);
        Points[*Count].Y = (uint16_t)(y * RMI_REPORT_MAX_Y / Sensor->MaxY);
        ++*Count;
    }
    return true;
}
