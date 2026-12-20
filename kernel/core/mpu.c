#include "core/mpu.h"

#include "core/memmap.h"
#include "hardware/psram.h"
#include "hardware/structs/m33.h"
#include "pico/platform.h"

#define RBAR_RW_ANY 0x2u
#define RBAR_RO_ANY 0x6u
#define RLAR_ENABLE 0x1u

// A region covers whole units of 32 bytes; attribute 0 of MAIR0 is used for both.
static void region(unsigned n, uint32_t base, uint32_t size, uint32_t access)
{
    m33_hw->mpu_rnr = n;
    m33_hw->mpu_rbar = base | access;
    m33_hw->mpu_rlar = ((base + size - 1) & ~0x1fu) | RLAR_ENABLE;
}

void mpu_init(void)
{
    // ordinary memory, as opposed to device registers
    m33_hw->mpu_mair[0] = 0xff;
    region(0, XIP_BASE, PICO_FLASH_SIZE_BYTES, RBAR_RO_ANY);
    region(1, PSRAM_BASE, psram_get_size(), RBAR_RW_ANY);
    // PRIVDEFENA leaves privileged code with the processor's default map outside the regions
    m33_hw->mpu_ctrl = M33_MPU_CTRL_PRIVDEFENA_BITS | M33_MPU_CTRL_ENABLE_BITS;
    __asm volatile("dsb\n isb");
}
