// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_RANS_HPP
#define TAKX_RANS_HPP

// Umbrella header for the TAK-X entropy coding engine (Modes 0..5):
// - takx_bitstream.hpp    : symbol/extra-bit tables, FastBitWriter/Reader, empirical freq tables
// - takx_rans_models.hpp  : Mode 4 (ParamGgdModel) and Mode 5 (FastGgdModel) LUT banks & modulation
// - takx_rans_encode.hpp  : residual encoders (Rice, empirical 1-ctx rANS, Mode 4, Mode 5, RD estimators)
// - takx_rans_decode.hpp  : residual decoders (Modes 0..5)
#include "takx/takx_bitstream.hpp"
#include "takx/takx_rans_decode.hpp"
#include "takx/takx_rans_encode.hpp"
#include "takx/takx_rans_models.hpp"

#endif // TAKX_RANS_HPP
