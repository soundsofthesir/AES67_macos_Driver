//
// PortableUtil.h
// AES67 macOS Driver
// Small helpers that avoid undefined behaviour and portability traps (#124)
//

#pragma once

#include <cstdint>
#include <random>

namespace aes67::util {

/// A uniformly distributed byte.
///
/// std::uniform_int_distribution<IntType> only permits short, int, long,
/// long long and their unsigned forms. uint8_t is a char type, so
/// uniform_int_distribution<uint8_t> is undefined behaviour. Draw an
/// unsigned over [0, 255] instead and narrow explicitly; conversion to an
/// unsigned type is well-defined and loses nothing here.
template <class Engine>
inline uint8_t randomByte(Engine& engine) {
    std::uniform_int_distribution<unsigned> distribution(0u, 255u);
    return static_cast<uint8_t>(distribution(engine));
}

} // namespace aes67::util