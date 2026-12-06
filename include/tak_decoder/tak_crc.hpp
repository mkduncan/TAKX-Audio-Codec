// SPDX-License-Identifier: LGPL-2.1-or-later
// Copyright (c) 2026 Snesnopic
// Copyright (c) 2026 mkduncan (modifications for TAKX Audio Codec)
// Modified from Snesnopic/takdecomp src/core/include/tak_decoder/tak_crc.hpp
#ifndef TAK_DECOMP_CRC_HPP
#define TAK_DECOMP_CRC_HPP

#include <cstddef>
#include <cstdint>

namespace takdecomp {
    uint32_t compute_crc24(const uint8_t *data, size_t len);
} // namespace takdecomp

#endif // TAK_DECOMP_CRC_HPP
