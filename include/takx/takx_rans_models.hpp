// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_RANS_MODELS_HPP
#define TAKX_RANS_MODELS_HPP

#include "takx/det_math.hpp"
#include "takx/takx_bitstream.hpp"
#include "takx/takx_rans_tables.hpp"
#include <algorithm>
#include <array>
#include <cstdint>

namespace takx {
    namespace rans {

        // =========================================================================
        // Precomputed Startup Bank for Mode 4 (ParametricGgdRans, M = 4096)
        // =========================================================================
        struct ParamGgdModel {
            std::array<uint16_t, kParamSyms> freqs{};
            std::array<uint16_t, kParamSyms> cdfs{};
            std::array<uint16_t, kParamSyms> cost_q6{};
        };

        // Precomputed exact normalized frequencies (sum = 4096) for 4 Generalized-Gaussian shapes
        // (beta in {1.10, 1.55, 1.95, 2.25}) x 16 quarter-octave scales -> zero startup pow/exp cost
        // and IEEE/libm-independent bit-exactness across every CPU/OS.
        inline constexpr uint16_t kParamGgdFreqs[4][16][45] = {
            {
                {3544, 245, 245, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3208, 388, 388, 34, 34, 3, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2828, 528, 528, 77, 77, 10, 10, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2440, 641, 641, 137, 137, 27, 27, 5, 5, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2030, 719, 719, 216, 216, 61, 61, 16, 16, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1648, 744, 744, 294, 294, 110, 110, 40, 40, 14, 14, 5, 5, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1338, 722, 722, 350, 350, 163, 163, 74, 74, 33, 33, 14, 14, 6, 6, 3, 3, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1074, 668, 668, 381, 381, 211, 211, 114, 114, 61, 61, 32, 32, 17, 17, 9, 9, 4, 4, 2, 2, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1},
                {864, 599, 599, 386, 386, 243, 243, 151, 151, 92, 92, 56, 56, 34, 34, 20, 20, 12, 12, 7, 7, 4, 4,
                 2,   2,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 1},
                {693, 523, 523, 371, 371, 258, 258, 177, 177, 121, 121, 82, 82, 55, 55, 37, 37, 24, 24, 16, 16, 11, 11,
                 7,   7,   5,   5,   3,   3,   2,   2,   1,   6,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1},
                {560, 451, 451, 344, 344, 258, 258, 192, 192, 142, 142, 104, 104, 76, 76,
                 55,  55,  40,  40,  29,  29,  21,  21,  15,  15,  11,  11,  7,   7,  5,
                 5,   4,   20,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {488, 406, 406, 321, 321, 252, 252, 195, 195, 151, 151, 115, 115, 88, 88,
                 67,  67,  51,  51,  38,  38,  29,  29,  22,  22,  16,  16,  12,  12, 9,
                 9,   7,   42,  4,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {433, 368, 368, 300, 300, 243, 243, 194, 194, 155, 155, 123, 123, 97, 97,
                 77,  77,  60,  60,  47,  47,  37,  37,  29,  29,  22,  22,  17,  17, 13,
                 13,  10,  70,  8,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {364, 322, 322, 272, 272, 227, 227, 189, 189, 156, 156, 129, 129, 106, 106,
                 87,  87,  71,  71,  58,  58,  47,  47,  38,  38,  31,  31,  25,  25,  20,
                 20,  16,  125, 21,  4,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {310, 280, 280, 243, 243, 209, 209, 179, 179, 153, 153, 130, 130, 111, 111,
                 94,  94,  79,  79,  67,  67,  56,  56,  47,  47,  40,  40,  33,  33,  28,
                 28,  23,  198, 45,  12,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {268, 242, 242, 215, 215, 190, 190, 167, 167, 147, 147, 128, 128, 112, 112,
                 97,  97,  85,  85,  73,  73,  64,  64,  55,  55,  48,  48,  41,  41,  35,
                 35,  31,  276, 83,  29,  2,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
            {
                {3514, 269, 269, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3128, 453, 453, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2674, 650, 650, 41, 41, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2214, 804, 804, 110, 110, 8, 8, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1758, 884, 884, 226, 226, 37, 37, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1378, 871, 871, 344, 344, 100, 100, 23, 23, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1088, 800, 800, 420, 420, 179, 179, 64, 64, 20, 20, 5, 5, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {854, 700, 700, 449, 449, 249, 249, 122, 122, 54, 54, 22, 22, 8, 8, 3, 3, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1},
                {684, 597, 597, 437, 437, 289, 289, 175, 175, 99, 99, 52, 52, 26, 26, 12, 12, 5, 5, 2, 2, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1},
                {542, 500, 500, 402, 402, 300, 300, 211, 211, 141, 141, 90, 90, 55, 55, 32, 32, 18, 18, 10, 10, 5, 5,
                 3,   3,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1,  1,  1},
                {443, 417, 417, 356, 356, 289, 289, 224, 224, 168, 168, 121, 121, 85, 85,
                 58,  58,  38,  38,  25,  25,  16,  16,  10,  10,  6,   6,   3,   3,  2,
                 2,   1,   4,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {380, 367, 367, 324, 324, 274, 274, 224, 224, 177, 177, 137, 137, 103, 103,
                 76,  76,  54,  54,  38,  38,  27,  27,  18,  18,  12,  12,  8,   8,   5,
                 5,   3,   13,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {336, 328, 328, 295, 295, 257, 257, 218, 218, 180, 180, 145, 145, 115, 115,
                 89,  89,  68,  68,  51,  51,  38,  38,  27,  27,  20,  20,  14,  14,  10,
                 10,  7,   31,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {282, 281, 281, 260, 260, 233, 233, 205, 205, 177, 177, 150, 150, 125, 125,
                 103, 103, 83,  83,  67,  67,  53,  53,  41,  41,  32,  32,  24,  24,  18,
                 18,  14,  80,  5,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {242, 241, 241, 226, 226, 208, 208, 188, 188, 168, 168, 148, 148, 129, 129,
                 110, 110, 94,  94,  79,  79,  66,  66,  54,  54,  44,  44,  36,  36,  29,
                 29,  23,  162, 18,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {211, 205, 205, 196, 196, 184, 184, 170, 170, 156, 156, 141, 141, 126, 126,
                 112, 112, 99,  99,  87,  87,  75,  75,  65,  65,  56,  56,  47,  47,  40,
                 40,  34,  267, 49,  7,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
            {
                {3508, 273, 273, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3106, 473, 473, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2598, 712, 712, 17, 17, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2092, 904, 904, 78, 78, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1618, 981, 981, 220, 220, 19, 19, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1252, 933, 933, 375, 375, 85, 85, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {980, 826, 826, 468, 468, 185, 185, 52, 52, 10, 10, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {766, 700, 700, 490, 490, 275, 275, 124, 124, 45, 45, 13, 13, 3, 3, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1},
                {608, 582, 582, 464, 464, 320, 320, 192, 192, 101, 101, 46, 46, 18, 18, 6, 6, 2, 2, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1},
                {488, 478, 478, 413, 413, 325, 325, 234, 234, 154, 154, 93, 93, 51, 51, 26, 26, 12, 12, 5, 5, 2, 2,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1, 1, 1},
                {392, 393, 393, 356, 356, 305, 305, 245, 245, 186, 186, 134, 134, 91, 91,
                 58,  58,  35,  35,  20,  20,  11,  11,  6,   6,   3,   3,   1,   1,  1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1},
                {344, 343, 343, 319, 319, 283, 283, 240, 240, 195, 195, 152, 152, 113, 113,
                 81,  81,  55,  55,  36,  36,  23,  23,  14,  14,  8,   8,   4,   4,   2,
                 2,   1,   3,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {302, 302, 303, 287, 287, 262, 262, 230, 230, 196, 196, 161, 161, 128, 128,
                 98,  98,  73,  73,  52,  52,  36,  36,  25,  25,  16,  16,  10,  10,  6,
                 6,   4,   13,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {257, 258, 258, 249, 249, 233, 233, 212, 212, 188, 188, 163, 163, 138, 138,
                 114, 114, 92,  92,  72,  72,  56,  56,  42,  42,  31,  31,  22,  22,  15,
                 15,  10,  47,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {217, 218, 218, 214, 214, 204, 204, 191, 191, 175, 175, 158, 158, 140, 140,
                 122, 122, 104, 104, 88,  88,  72,  72,  59,  59,  47,  47,  37,  37,  28,
                 28,  22,  126, 6,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {189, 187, 187, 183, 183, 177, 177, 169, 169, 159, 159, 147, 147, 135, 135,
                 122, 122, 109, 109, 96,  96,  84,  84,  72,  72,  61,  61,  51,  51,  43,
                 43,  35,  245, 26,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
            {
                {3508, 273, 273, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {3100, 477, 477, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2572, 736, 736, 6, 6, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {2022, 962, 962, 55, 55, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1542, 1035, 1035, 212, 212, 11, 11, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,    1,    1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {1184, 963, 963, 395, 395, 74, 74, 6, 6, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,    1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {924, 835, 835, 498, 498, 188, 188, 42, 42, 6, 6, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {726, 695, 695, 514, 514, 291, 291, 123, 123, 38, 38, 8, 8, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
                {574, 571, 571, 477, 477, 340, 340, 203, 203, 100, 100, 40, 40, 13, 13, 3, 3, 1, 1, 1, 1, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1, 1, 1, 1, 1, 1, 1},
                {462, 462, 462, 417, 417, 340, 340, 249, 249, 163, 163, 94, 94, 48, 48, 21, 21, 8, 8, 3, 3, 1, 1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1, 1, 1, 1, 1},
                {376, 377, 377, 354, 354, 312, 312, 258, 258, 198, 198, 142, 142, 93, 93, 57, 57, 32, 32, 16, 16, 8, 8,
                 3,   3,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,  1,  1,  1,  1,  1,  1,  1,  1},
                {326, 326, 326, 314, 314, 287, 287, 250, 250, 206, 206, 162, 162, 120, 120,
                 84,  84,  55,  55,  34,  34,  20,  20,  11,  11,  5,   5,   3,   3,   1,
                 1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {288, 288, 288, 281, 281, 263, 263, 237, 237, 205, 205, 171, 171, 136, 136,
                 104, 104, 76,  76,  52,  52,  35,  35,  22,  22,  13,  13,  7,   7,   4,
                 4,   2,   6,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {245, 245, 246, 242, 242, 231, 231, 215, 215, 195, 195, 171, 171, 146, 146,
                 121, 121, 98,  98,  76,  76,  57,  57,  41,  41,  29,  29,  20,  20,  13,
                 13,  8,   30,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {207, 208, 208, 207, 207, 201, 201, 191, 191, 178, 178, 163, 163, 147, 147,
                 129, 129, 111, 111, 93,  93,  77,  77,  61,  61,  48,  48,  37,  37,  27,
                 27,  20,  100, 2,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
                {179, 179, 179, 177, 177, 173, 173, 167, 167, 159, 159, 147, 147, 136, 136,
                 124, 124, 112, 112, 99,  99,  87,  87,  75,  75,  64,  64,  54,  54,  45,
                 45,  37,  237, 16,  1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1},
            },
        };

        inline const std::array<std::array<ParamGgdModel, 16>, 4> &get_param_ggd_bank() noexcept {
            struct BankHolder {
                std::array<std::array<ParamGgdModel, 16>, 4> bank{};
                BankHolder() noexcept {
                    for (size_t sh = 0; sh < 4u; ++sh) {
                        for (size_t sc = 0; sc < 16u; ++sc) {
                            auto &pm = bank[sh][sc];
                            uint32_t cum = 0;
                            for (size_t s = 0; s < static_cast<size_t>(kParamSyms); ++s) {
                                uint16_t const f = kParamGgdFreqs[sh][sc][s];
                                pm.freqs[s] = f;
                                pm.cdfs[s] = static_cast<uint16_t>(cum);
                                double const bits = 12.0 - takx::det::det_log2(static_cast<double>(f)) +
                                                    static_cast<double>(s < 44u ? kParamExtraBitsTable[s] : 20u);
                                pm.cost_q6[s] = static_cast<uint16_t>(takx::det::round_bounded_i64(bits * 64.0));
                                cum += f;
                            }
                        }
                    }
                }
            };
            static const BankHolder kHolder;
            return kHolder.bank;
        }

        // The tables of the decoder take 192 or 256 KiB for each shape. Each is made when a stream first needs it,
        // so that a program pays only for what it decodes, and throws std::bad_alloc when there is no memory left.
        // They are never freed: a thread may still decode while the program ends.
        //
        // Packed slot: bits [0..7] = sym, [8..19] = freq-1, [20..31] = bias (slot - cdf)
        inline const std::array<std::array<uint32_t, kParamProbScale>, 16> &get_param_ggd_dec_slots(int shape) {
            using ShapeSlots = std::array<std::array<uint32_t, kParamProbScale>, 16>;
            struct SlotHolder {
                ShapeSlots slots{};
                explicit SlotHolder(size_t sh) noexcept {
                    for (size_t sc = 0; sc < 16u; ++sc) {
                        uint32_t cum = 0;
                        for (size_t s = 0; s < static_cast<size_t>(kParamSyms); ++s) {
                            uint16_t const f = kParamGgdFreqs[sh][sc][s];
                            uint32_t const base_slot =
                                static_cast<uint32_t>(s) | ((static_cast<uint32_t>(f) - 1u) << 8);
                            for (uint32_t j = 0; j < f; ++j) {
                                slots[sc][cum + j] = base_slot | (j << 20);
                            }
                            cum += f;
                        }
                    }
                }
            };
            switch (shape & 3) {
            case 0: {
                static const SlotHolder *const h = new SlotHolder(0);
                return h->slots;
            }
            case 1: {
                static const SlotHolder *const h = new SlotHolder(1);
                return h->slots;
            }
            case 2: {
                static const SlotHolder *const h = new SlotHolder(2);
                return h->slots;
            }
            default: {
                static const SlotHolder *const h = new SlotHolder(3);
                return h->slots;
            }
            }
        }

        inline void param_mode_to_kb_lut(int mode, int &kb, int &lut_idx) noexcept {
            if (mode < 16) {
                kb = 0;
                lut_idx = mode;
            } else {
                kb = (mode - 12) >> 2;
                lut_idx = 12 + ((mode - 12) & 3);
            }
        }

        // Expected zigzag magnitude in Q4 units (16 * mu) for mode 0..115 (used for cross-ch parent comparison).
        inline uint64_t param_mode_mu_q4(int mode) noexcept {
            static constexpr uint16_t kBaseMuQ4[16] = {3,  6,  9,  13,  18,  26,  34,  46,
                                                       59, 76, 96, 112, 128, 152, 181, 215};
            if (mode < 16) return kBaseMuQ4[mode];
            int const kb = (mode - 12) >> 2;
            int const li = 12 + ((mode - 12) & 3);
            return static_cast<uint64_t>(kBaseMuQ4[li]) << std::min(kb, 30);
        }

        inline uint64_t parent_env_q4_at(const int64_t *par, int len, int idx) noexcept {
            uint64_t const u0 = std::min<uint64_t>(zigzag_encode(par[idx > 0 ? (idx - 1) : 0]), 1ULL << 36);
            uint64_t const u1 = std::min<uint64_t>(zigzag_encode(par[idx]), 1ULL << 36);
            uint64_t const u2 =
                std::min<uint64_t>(zigzag_encode(par[(idx + 1 < len) ? (idx + 1) : (len - 1)]), 1ULL << 36);
            return (u0 + 2ULL * u1 + u2) << 2; // Q4
        }

        inline int modulate_param_mode(int base_m, uint8_t mod_mode, uint64_t prev_q, uint64_t scaled_par_q4) noexcept {
            int m = base_m;
            if (mod_mode == 1u) {
                if (prev_q >= 22ULL)
                    m = std::min(115, m + 1);
                else if (prev_q <= 2ULL && m >= 4)
                    m = std::max(0, m - 1);
            } else if (mod_mode == 2u) {
                uint64_t const ref_q4 = param_mode_mu_q4(base_m);
                if (scaled_par_q4 > (ref_q4 << 1))
                    m = std::min(115, m + 2);
                else if (scaled_par_q4 > ref_q4 + (ref_q4 >> 1))
                    m = std::min(115, m + 1);
                else if ((scaled_par_q4 << 1) < ref_q4 && m >= 4)
                    m = std::max(0, m - 1);
            }
            return m;
        }

        inline constexpr std::array<int, 4> kSegLengths = {32, 64, 128, 256};

        // =========================================================================
        // Mode 5: FastRans16 (16-bit Renorm, Mag+Sign, 8 Shapes x 1/8-Octave Scales)
        // =========================================================================
        struct FastGgdModel {
            std::array<uint16_t, kFastSyms> freqs{};
            std::array<uint16_t, kFastSyms> cdfs{};
            std::array<uint16_t, 32> cost_q6{};
        };

        inline const std::array<std::array<FastGgdModel, 24>, 8> &get_fast_ggd_bank() noexcept {
            struct BankHolder {
                std::array<std::array<FastGgdModel, 24>, 8> bank{};
                BankHolder() noexcept {
                    for (size_t sh = 0; sh < 8u; ++sh) {
                        for (size_t sc = 0; sc < 24u; ++sc) {
                            auto &fm = bank[sh][sc];
                            uint32_t cum = 0;
                            for (size_t s = 0; s < static_cast<size_t>(kFastSyms); ++s) {
                                uint16_t const f = kFastGgdFreqs[sh][sc][s];
                                fm.freqs[s] = f;
                                fm.cdfs[s] = static_cast<uint16_t>(cum);
                                double const bits = 11.0 - takx::det::det_log2(static_cast<double>(f)) +
                                                    static_cast<double>(s < 24u ? kFastExtraBitsTable[s] : 18u);
                                fm.cost_q6[s] = static_cast<uint16_t>(takx::det::round_bounded_i64(bits * 64.0));
                                cum += f;
                            }
                        }
                    }
                }
            };
            static const BankHolder kHolder;
            return kHolder.bank;
        }

        // Packed slot (32-bit, 8 KiB per scale):
        // bits [0..4] = sym (0..24), bits [5..15] = freq - 1 (0..2047), bits [16..26] = bias (0..2047)
        inline const std::array<std::array<uint32_t, kFastProbScale>, 24> &get_fast_ggd_dec_slots(int shape) {
            using ShapeSlots = std::array<std::array<uint32_t, kFastProbScale>, 24>;
            struct SlotHolder {
                ShapeSlots slots{};
                explicit SlotHolder(size_t sh) noexcept {
                    for (size_t sc = 0; sc < 24u; ++sc) {
                        uint32_t cum = 0;
                        for (size_t s = 0; s < static_cast<size_t>(kFastSyms); ++s) {
                            uint16_t const f = kFastGgdFreqs[sh][sc][s];
                            uint32_t const base_slot =
                                static_cast<uint32_t>(s) | ((static_cast<uint32_t>(f) - 1u) << 5);
                            for (uint32_t j = 0; j < f; ++j) {
                                slots[sc][cum + j] = base_slot | (j << 16);
                            }
                            cum += f;
                        }
                    }
                }
            };
            switch (shape & 7) {
            case 0: {
                static const SlotHolder *const h = new SlotHolder(0);
                return h->slots;
            }
            case 1: {
                static const SlotHolder *const h = new SlotHolder(1);
                return h->slots;
            }
            case 2: {
                static const SlotHolder *const h = new SlotHolder(2);
                return h->slots;
            }
            case 3: {
                static const SlotHolder *const h = new SlotHolder(3);
                return h->slots;
            }
            case 4: {
                static const SlotHolder *const h = new SlotHolder(4);
                return h->slots;
            }
            case 5: {
                static const SlotHolder *const h = new SlotHolder(5);
                return h->slots;
            }
            case 6: {
                static const SlotHolder *const h = new SlotHolder(6);
                return h->slots;
            }
            default: {
                static const SlotHolder *const h = new SlotHolder(7);
                return h->slots;
            }
            }
        }

        inline void fast_mode_to_kb_lut(int mode, int &kb, int &lut_idx) noexcept {
            if (mode < 16) {
                kb = 0;
                lut_idx = mode;
            } else {
                kb = 1 + ((mode - 16) >> 3);
                lut_idx = 16 + ((mode - 16) & 7);
            }
        }

        inline uint64_t fast_mode_mu_q4(int mode) noexcept {
            static constexpr uint16_t kBaseMuQ4[24] = {1,  1,  2,  4,  5,  8,  11, 15, 19, 24, 30, 36,
                                                       44, 52, 62, 73, 40, 44, 48, 52, 57, 62, 67, 73};
            if (mode < 16) return kBaseMuQ4[mode];
            int const kb = 1 + ((mode - 16) >> 3);
            int const li = 16 + ((mode - 16) & 7);
            return static_cast<uint64_t>(kBaseMuQ4[li]) << std::min(kb, 30);
        }

        template <typename T> inline uint64_t fast_parent_env_q4_at(const T *par, int len, int idx) noexcept {
            auto abs_t = [](T v) noexcept -> uint64_t {
                int64_t const v64 = static_cast<int64_t>(v);
                return std::min<uint64_t>((v64 < 0) ? (0ULL - static_cast<uint64_t>(v64)) : static_cast<uint64_t>(v64),
                                          1ULL << 36);
            };
            uint64_t const a0 = abs_t(par[idx > 0 ? (idx - 1) : 0]);
            uint64_t const a1 = abs_t(par[idx]);
            uint64_t const a2 = abs_t(par[(idx + 1 < len) ? (idx + 1) : (len - 1)]);
            return (a0 + 2ULL * a1 + a2) << 2; // Q4 mean magnitude
        }

        inline int modulate_fast_mode(int base_m, uint8_t mod_mode, uint32_t lane_ema,
                                      uint64_t scaled_par_q4) noexcept {
            int m = base_m;
            if (mod_mode == 1u) {
                if (lane_ema >= 12u)
                    m = std::min(255, m + 3);
                else if (lane_ema >= 8u)
                    m = std::min(255, m + 2);
                else if (lane_ema >= 6u)
                    m = std::min(255, m + 1);
                else if (lane_ema <= 1u && m >= 8)
                    m = std::max(0, m - 2);
                else if (lane_ema <= 2u && m >= 6)
                    m = std::max(0, m - 1);
            } else if (mod_mode == 2u) {
                uint64_t const ref_q4 = fast_mode_mu_q4(base_m);
                if (scaled_par_q4 > (ref_q4 << 1))
                    m = std::min(255, m + 4);
                else if (scaled_par_q4 > ref_q4 + (ref_q4 >> 1))
                    m = std::min(255, m + 2);
                else if (scaled_par_q4 > ref_q4 + (ref_q4 >> 2))
                    m = std::min(255, m + 1);
                else if ((scaled_par_q4 << 2) < ref_q4 && m >= 8)
                    m = std::max(0, m - 3);
                else if ((scaled_par_q4 << 1) < ref_q4 && m >= 6)
                    m = std::max(0, m - 2);
                else if (scaled_par_q4 * 3ULL < (ref_q4 << 1) && m >= 4)
                    m = std::max(0, m - 1);
            }
            return m;
        }

        inline constexpr std::array<int, 4> kFastSegLengths = {16, 32, 64, 128};

        inline constexpr std::array<uint8_t, 256> kFTokenSym256 = []() constexpr {
            std::array<uint8_t, 256> t{};
            for (uint32_t q = 0; q < 256u; ++q) {
                if (q < 16u) {
                    t[q] = static_cast<uint8_t>(q);
                } else {
                    int msb = 4;
                    uint32_t v = q;
                    while (v >= 32u) {
                        v >>= 1;
                        ++msb;
                    }
                    uint32_t const sub = (q >> (msb - 1)) & 1u;
                    t[q] = static_cast<uint8_t>(16 + 2 * (msb - 4) + static_cast<int>(sub));
                }
            }
            return t;
        }();

        inline int fast_mu_to_center_m(double mu) noexcept {
            if (mu < 5.00) {
                static constexpr double kMus[16] = {0.04, 0.08, 0.14, 0.22, 0.33, 0.48, 0.68, 0.92,
                                                    1.20, 1.52, 1.88, 2.28, 2.74, 3.26, 3.86, 4.55};
                int m = 0;
                for (int j = 1; j < 16; ++j) {
                    if (mu >= 0.5 * (kMus[j - 1] + kMus[j])) m = j;
                }
                if (mu >= 4.78) m = 16;
                return m;
            }
            int const delta = static_cast<int>(
                takx::det::round_bounded_i64(8.0 * takx::det::det_log2(std::clamp(mu / 5.00, 1.0, 1.0e18))));
            return std::clamp(16 + delta, 16, 255);
        }

        // Fast 8-shape ranking via a single (lut_idx, sym) histogram pass (~10 us for 16k samples).
        inline void rank_fast_ggd_shapes(const uint64_t *abs_r, int len, int &best_shape_out,
                                         int &second_shape_out) noexcept {
            constexpr int kSegShift = 6; // 64
            constexpr int kSegLen = 64;
            int const num_segs = (len + kSegLen - 1) >> kSegShift;
            uint32_t hist[24][kFastSyms]{};
            uint32_t li_mask = 0u;
            for (int b = 0; b < num_segs; ++b) {
                int const s0 = b << kSegShift;
                int const s1 = std::min(len, s0 + kSegLen);
                uint64_t seg_or = 0ULL;
                uint64_t seg_sum = 0ULL;
                for (int i = s0; i < s1; ++i) {
                    uint64_t const a = abs_r[i];
                    seg_or |= a;
                    seg_sum += a;
                }
                double sum_a = 0.0;
                if ((seg_or >> 47) == 0ULL) [[likely]] {
                    sum_a = static_cast<double>(seg_sum);
                } else {
                    for (int i = s0; i < s1; ++i) sum_a += static_cast<double>(abs_r[i]);
                }
                int const cm = fast_mu_to_center_m(sum_a / static_cast<double>(s1 - s0));
                int kb = 0, li = 0;
                fast_mode_to_kb_lut(cm, kb, li);
                li_mask |= (1u << li);
                uint32_t *h = hist[li];
                for (int i = s0; i < s1; ++i) {
                    uint64_t const q = abs_r[i] >> kb;
                    if (q < 256ULL) [[likely]] {
                        h[kFTokenSym256[static_cast<size_t>(q)]]++;
                    } else {
                        h[24]++;
                    }
                }
            }
            const auto &bank = get_fast_ggd_bank();
            uint64_t best0 = UINT64_MAX, best1 = UINT64_MAX;
            int s0 = 4, s1 = 3;
            for (int sh = 0; sh < 8; ++sh) {
                uint64_t cost = 0;
                uint32_t mask = li_mask;
                while (mask != 0u) {
                    int const li = std::countr_zero(mask);
                    mask &= mask - 1u;
                    const auto &cq = bank[static_cast<size_t>(sh)][static_cast<size_t>(li)].cost_q6;
                    const uint32_t *h = hist[li];
                    for (int s = 0; s < kFastSyms; ++s) {
                        cost += static_cast<uint64_t>(h[s]) * static_cast<uint64_t>(cq[static_cast<size_t>(s)]);
                    }
                }
                if (cost < best0) {
                    best1 = best0;
                    s1 = s0;
                    best0 = cost;
                    s0 = sh;
                } else if (cost < best1) {
                    best1 = cost;
                    s1 = sh;
                }
            }
            best_shape_out = s0;
            second_shape_out = s1;
        }

    } // namespace rans
} // namespace takx

#endif // TAKX_RANS_MODELS_HPP
