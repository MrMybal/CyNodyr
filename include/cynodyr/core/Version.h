#pragma once

/// @file Version.h
/// Library version and wire protocol revision.

#include <cstdint>
#include <string_view>

#define CYNODYR_VERSION_MAJOR 0
#define CYNODYR_VERSION_MINOR 1
#define CYNODYR_VERSION_PATCH 0
#define CYNODYR_VERSION_STRING "0.1.0"

namespace cynodyr {

inline constexpr unsigned kVersionMajor = CYNODYR_VERSION_MAJOR;
inline constexpr unsigned kVersionMinor = CYNODYR_VERSION_MINOR;
inline constexpr unsigned kVersionPatch = CYNODYR_VERSION_PATCH;
inline constexpr std::string_view kVersionString = CYNODYR_VERSION_STRING;

/// Revision of the CyNodyr wire protocol. Two endpoints must agree on it to open a session.
inline constexpr std::uint16_t kWireProtocolVersion = 1;

/// First bytes of the session hello: "CYND".
inline constexpr std::uint32_t kWireMagic = 0x444E5943u;

} // namespace cynodyr
