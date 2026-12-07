// SPDX-License-Identifier: MIT
// Copyright (c) 2026 mkduncan
#ifndef TAKX_VERSION_HPP
#define TAKX_VERSION_HPP

#define TAKX_VERSION_MAJOR 2
#define TAKX_VERSION_MINOR 1
#define TAKX_VERSION_PATCH 1
#define TAKX_VERSION_STRING "2.1.1"
#define TAKX_FORMAT_VERSION_STRING "v2.1"

namespace takx {
    inline constexpr int kVersionMajor = TAKX_VERSION_MAJOR;
    inline constexpr int kVersionMinor = TAKX_VERSION_MINOR;
    inline constexpr int kVersionPatch = TAKX_VERSION_PATCH;
    inline constexpr const char *kVersionString = TAKX_VERSION_STRING;
    inline constexpr const char *kFormatVersionString = TAKX_FORMAT_VERSION_STRING;
} // namespace takx

#endif // TAKX_VERSION_HPP
