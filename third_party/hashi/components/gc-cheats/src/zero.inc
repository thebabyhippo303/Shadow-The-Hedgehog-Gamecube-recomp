// SPDX-License-Identifier: GPL-3.0-only
// Copyright (c) 2026 The Nimbus Recompilation Project.
//
    // RT-gcncrypt-0004: pending multi-line payloads precede opcode decoding.
    if (fill) {
      fill = 0;
      const unsigned width = (last >> 25) & 3;
      if (width == 3) {
        snprintf(c->status, sizeof c->status, "fill & slide with an invalid size");
        return 0;
      }
      const unsigned element = 1u << width;
      const unsigned repetitions = (data >> 16) & 255;
      const int address_delta = (int)(data & 0x7fff) - (int)(data & 0x8000);
      const int value_delta = (int)((data >> 24) & 127) - (int)((data >> 24) & 128);
      u32 destination = (last & UINT32_C(0x01ffffff)) | UINT32_C(0x80000000);
      u32 value = addr;
      for (unsigned item = 0; item < repetitions; ++item) {
        wr(c, destination, (int)element, value);
        destination += (u32)(address_delta * (int)element);
        value += (u32)value_delta;
      }
      continue;
    }
    if (copy) {
      copy = 0;
      if ((data & UINT32_C(0x00ff0000)) != 0) {
        snprintf(c->status, sizeof c->status, "memory copy with an invalid value");
        return 0;
      }
      u32 destination = last & ~UINT32_C(0x06000000);
      u32 source = (addr & UINT32_C(0x01ffffff)) | UINT32_C(0x80000000);
      if ((data >> 24) != 0) {
        destination = rd(destination, 4);
        source = rd(source, 4);
      }
      const unsigned length = data & 0x7fff;
      for (unsigned byte = 0; byte < length; ++byte)
        wr(c, destination + byte, 1, rd(source + byte, 1));
      continue;
    }
    if (addr >= 0x2000 && addr <= 0x2fff) {
      snprintf(c->status, sizeof c->status, "modifies the Action Replay itself (not supported)");
      return 0;
    }
    if (addr == 0) {
      const unsigned zero_type = data >> 29;
      if (zero_type == 0)
        return 1;
      if (zero_type == 2)
        continue;
      if (zero_type == 4) {
        last = data;
        copy = ((data >> 25) & 3) == 3;
        fill = !copy;
        continue;
      }
      snprintf(c->status, sizeof c->status, "zero code %u is not supported", zero_type);
      return 0;
    }
