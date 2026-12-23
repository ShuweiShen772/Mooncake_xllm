#include "crc_checksum.h"

#include <array>

#if defined(__linux__) && defined(__aarch64__) && defined(__AARCH64EL__)
#include <arm_neon.h>
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

namespace mooncake {

namespace {

constexpr uint64_t kCrc64EcmaPolynomial = 0x42F0E1EBA9EA3693ULL;

// Advance the register by one byte with a zero input byte. Feeding one message
// byte is `(crc << 8) ^ table[0][(crc >> 56) ^ byte]`, so composing this
// function k times yields the table for a byte that still has k more byte
// positions to travel.
constexpr uint64_t AdvanceOneByte(uint64_t crc, const uint64_t* base_table) {
    return (crc << 8) ^ base_table[crc >> 56];
}

// Slicing-by-8 tables. tables[0] is the classic byte-at-a-time table; tables[k]
// additionally advances the value by k more bytes. Total size is 16 KiB, which
// fits comfortably in L1d.
constexpr std::array<std::array<uint64_t, 256>, 8> MakeCrc64EcmaTables() {
    std::array<std::array<uint64_t, 256>, 8> tables{};
    for (size_t i = 0; i < 256; ++i) {
        uint64_t crc = static_cast<uint64_t>(i) << 56;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & (1ULL << 63)) != 0 ? (crc << 1) ^ kCrc64EcmaPolynomial
                                            : crc << 1;
        }
        tables[0][i] = crc;
    }
    for (size_t k = 1; k < 8; ++k) {
        for (size_t i = 0; i < 256; ++i) {
            tables[k][i] = AdvanceOneByte(tables[k - 1][i], tables[0].data());
        }
    }
    return tables;
}

constexpr auto kCrc64EcmaTables = MakeCrc64EcmaTables();
constexpr const auto& kCrc64EcmaTable = kCrc64EcmaTables[0];

// CRC-64/ECMA is defined MSB-first, so the first byte of the message must land
// in the most significant byte of the register. Written as explicit shifts to
// stay endian-independent; compilers fold this into a load plus a byte swap.
inline uint64_t LoadBigEndian64(const uint8_t* p) {
    return (static_cast<uint64_t>(p[0]) << 56) |
           (static_cast<uint64_t>(p[1]) << 48) |
           (static_cast<uint64_t>(p[2]) << 40) |
           (static_cast<uint64_t>(p[3]) << 32) |
           (static_cast<uint64_t>(p[4]) << 24) |
           (static_cast<uint64_t>(p[5]) << 16) |
           (static_cast<uint64_t>(p[6]) << 8) | static_cast<uint64_t>(p[7]);
}

inline uint64_t UpdateByteAtATime(uint64_t crc, const uint8_t* bytes,
                                  size_t size) {
    for (size_t i = 0; i < size; ++i) {
        const auto index = static_cast<uint8_t>((crc >> 56) ^ bytes[i]);
        crc = kCrc64EcmaTable[index] ^ (crc << 8);
    }
    return crc;
}

#if defined(__linux__) && defined(__aarch64__) && defined(__AARCH64EL__)
// A big-endian block represents a polynomial, with the high word in lane 1.
inline uint8x16_t ReverseBlock(uint8x16_t block) {
    block = vrev64q_u8(block);
    return vextq_u8(block, block, 8);
}

constexpr uint64_t XPower(unsigned bits) {
    uint64_t value = 1;
    for (unsigned i = 0; i < bits; i += 8)
        value = AdvanceOneByte(value, kCrc64EcmaTable.data());
    return value;
}

// Fold a 128-bit polynomial forward by Bits modulo the ECMA polynomial.
// The two products fit in 128 bits, so final reduction can be deferred.
template <unsigned Bits>
__attribute__((target("+crypto"))) inline uint8x16_t Fold(uint8x16_t block) {
    const auto words = vreinterpretq_u64_u8(block);
    constexpr auto low = XPower(Bits);
    constexpr auto high = XPower(Bits + 64);
    return vreinterpretq_u8_p128(vmull_p64(vgetq_lane_u64(words, 0), low) ^
                                 vmull_p64(vgetq_lane_u64(words, 1), high));
}

__attribute__((target("+crypto"))) uint64_t UpdatePmull(uint64_t crc,
                                                        const uint8_t* bytes,
                                                        size_t size) {
    // Four independent lanes hide PMULL latency. size is a multiple of 64.
    uint8x16_t lanes[4];
    for (int i = 0; i < 4; ++i)
        lanes[i] = ReverseBlock(vld1q_u8(bytes + 16 * i));
    lanes[0] ^=
        vreinterpretq_u8_u64(vcombine_u64(vdup_n_u64(0), vdup_n_u64(crc)));
    for (size_t offset = 64; offset < size; offset += 64) {
        for (int i = 0; i < 4; ++i)
            lanes[i] = Fold<512>(lanes[i]) ^
                       ReverseBlock(vld1q_u8(bytes + offset + 16 * i));
    }
    for (int i = 1; i < 4; ++i) lanes[0] = Fold<128>(lanes[0]) ^ lanes[i];
    uint8_t last[16];
    vst1q_u8(last, ReverseBlock(lanes[0]));
    return UpdateByteAtATime(0, last, sizeof(last));
}
#endif

}  // namespace

void CrcChecksum::Update(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);

    // The byte-at-a-time loop is latency bound: every table index depends on
    // the previous iteration's register value. Slicing-by-8 folds eight byte
    // steps into one, and the eight lookups are independent, so the CPU can
    // issue them in parallel. Measured ~4.8x on an Ice Lake Xeon (3.13 -> 0.65
    // ns/byte).
    uint64_t crc = crc_;
#if defined(__linux__) && defined(__aarch64__) && defined(__AARCH64EL__)
    static const bool pmull = (getauxval(AT_HWCAP) & HWCAP_PMULL) != 0;
    if (pmull && size >= 256) {
        const size_t bulk = size - size % 64;
        crc = UpdatePmull(crc, bytes, bulk);
        bytes += bulk;
        size -= bulk;
    }
#endif
    while (size >= 8) {
        crc ^= LoadBigEndian64(bytes);
        crc = kCrc64EcmaTables[7][crc >> 56] ^
              kCrc64EcmaTables[6][(crc >> 48) & 0xFF] ^
              kCrc64EcmaTables[5][(crc >> 40) & 0xFF] ^
              kCrc64EcmaTables[4][(crc >> 32) & 0xFF] ^
              kCrc64EcmaTables[3][(crc >> 24) & 0xFF] ^
              kCrc64EcmaTables[2][(crc >> 16) & 0xFF] ^
              kCrc64EcmaTables[1][(crc >> 8) & 0xFF] ^
              kCrc64EcmaTables[0][crc & 0xFF];
        bytes += 8;
        size -= 8;
    }
    crc_ = UpdateByteAtATime(crc, bytes, size);
}

uint64_t ComputeCrcChecksum(const void* data, size_t size) {
    CrcChecksum checksum;
    checksum.Update(data, size);
    return checksum.Finalize();
}

}  // namespace mooncake
