#ifndef PIMIX_CORE_CRC_H
#define PIMIX_CORE_CRC_H

#include <stddef.h>
#include <stdint.h>

// The checksums of ext4. Each goes on from the value it is given and returns the register as it
// is, not inverted, which is how ext4 stores them.

// CRC-32C (Castagnoli)
uint32_t crc32c(uint32_t crc, const void *data, size_t n);
// CRC-16 with the polynomial 0x8005, lowest bit first
uint16_t crc16(uint16_t crc, const void *data, size_t n);

#endif
