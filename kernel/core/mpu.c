#include "core/mpu.h"

#include "core/memmap.h"
#include "hardware/structs/m33.h"
#include "pico/platform.h"

#define RBAR_RW_ANY 0x2u
#define RBAR_RO_ANY 0x6u
#define RBAR_NO_RUN 0x1u
#define RLAR_ENABLE 0x1u

// Region 0 is flash; these two are whatever the running task's program may touch of the pool.
#define REGION_DATA 1
#define REGION_TEXT 2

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
    // PRIVDEFENA leaves privileged code with the processor's default map outside the regions
    m33_hw->mpu_ctrl = M33_MPU_CTRL_PRIVDEFENA_BITS | M33_MPU_CTRL_ENABLE_BITS;
    __asm volatile("dsb\n isb");
}

static void user_region(unsigned n, const struct mem_span *span, uint32_t access)
{
    if (span->size) {
        region(n, span->base, span->size, access);
    } else {
        m33_hw->mpu_rnr = n;
        m33_hw->mpu_rlar = 0;
    }
}

void mpu_user(const struct mem_span span[2])
{
    // nothing a program wrote can be run, so its data is not a way to bring code in
    user_region(REGION_DATA, &span[0], RBAR_RW_ANY | RBAR_NO_RUN);
    user_region(REGION_TEXT, &span[1], RBAR_RO_ANY);
    __asm volatile("dsb\n isb");
}
