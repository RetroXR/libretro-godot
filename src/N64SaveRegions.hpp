#pragma once

// RetroXR's N64 save regions: one libretro memory id per PHYSICAL save medium.
// Copies, kept identical: libretro-godot src/N64SaveRegions.hpp (the frontend)
// and libretro/n64_save_regions.h in RetroXR's mupen64plus-libretro-nx and
// parallel-n64 forks (the cores answering them).
//
// Both N64 cores publish every save medium in ONE RETRO_MEMORY_SAVE_RAM block,
// save_memory_data: eeprom[0x800], mempack[4][0x8000], sram[0x8000],
// flashram[0x20000] (parallel-n64 appends a disk field). Those are three
// different objects -- the cartridge's battery, a Controller Pak in a
// controller, a 64DD disk -- and one file per core for all of them is why a
// save made on one core is missing on the other. These ids name each one
// alone, the way snes9x names the Sufami Turbo's and BS-X's regions
// ((n << 8) | RETRO_MEMORY_SAVE_RAM). They point INTO the same memory the
// SAVE_RAM block does, so a frontend that only knows SAVE_RAM is unaffected;
// a frontend persisting these must not persist SAVE_RAM as well.
//
// Bytes are the cores' own, which is Project64's layout: EEPROM in cartridge
// order, SRAM and FlashRAM as host little-endian 32-bit words (sram.c indexes
// with ^S8). A hardware dump (Retrode, ED64) is big-endian and needs saveswap.
//
// RETRO_MEMORY_N64_DD_DISK is the loaded 64DD disk's full image, which exists
// only once the core has mounted it (inside the first retro_run, for both
// cores): its size is 0 until then. A frontend that answers
// RETRO_ENVIRONMENT_GET_N64_SAVE_REGIONS with true owns the disk's save, and
// the core then writes no <disk>.disk_save file of its own.

#include <libretro.h>

#ifndef RETRO_MEMORY_N64_EEPROM

#define RETRO_MEMORY_N64_EEPROM          ((0x40 << 8) | RETRO_MEMORY_SAVE_RAM)
#define RETRO_MEMORY_N64_SRAM            ((0x41 << 8) | RETRO_MEMORY_SAVE_RAM)
#define RETRO_MEMORY_N64_FLASHRAM        ((0x42 << 8) | RETRO_MEMORY_SAVE_RAM)
/** port 0-3 */
#define RETRO_MEMORY_N64_MEMPAK(port)    (((0x44 + (port)) << 8) | RETRO_MEMORY_SAVE_RAM)
#define RETRO_MEMORY_N64_DD_DISK         ((0x48 << 8) | RETRO_MEMORY_SAVE_RAM)

/**
 * Asked by the core when it mounts a 64DD disk.
 * @param[out] data <tt>bool *</tt>: true when the frontend persists
 * RETRO_MEMORY_N64_DD_DISK itself, so the core must not write the disk out.
 * @return \c true if the frontend knows the call.
 */
#define RETRO_ENVIRONMENT_GET_N64_SAVE_REGIONS (115 | RETRO_ENVIRONMENT_EXPERIMENTAL)

#endif
