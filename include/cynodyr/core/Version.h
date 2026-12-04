#pragma once

/// @file Version.h
/// Library version and wire protocol revision.

#include <cstdint>
#include <string_view>

#define CYNODYR_VERSION_MAJOR 0
#define CYNODYR_VERSION_MINOR 2
#define CYNODYR_VERSION_PATCH 4
#define CYNODYR_VERSION_STRING "0.2.4"

namespace cynodyr {

inline constexpr unsigned kVersionMajor = CYNODYR_VERSION_MAJOR;
inline constexpr unsigned kVersionMinor = CYNODYR_VERSION_MINOR;
inline constexpr unsigned kVersionPatch = CYNODYR_VERSION_PATCH;
inline constexpr std::string_view kVersionString = CYNODYR_VERSION_STRING;

/// Revision of the CyNodyr wire protocol. Two endpoints must agree on it to open a session.
/// 2 (CyNodyr 0.2): positions, distances and velocities are in centimetres, +Z up (CySkalyr's
/// convention); the bytes are laid out as in revision 1, whose positions were in metres.
inline constexpr std::uint16_t kWireProtocolVersion = 2;

/// First bytes of the session hello: "CYND".
inline constexpr std::uint32_t kWireMagic = 0x444E5943u;

/// False when CyNodyr's own sources were compiled with implicit FMA contraction or fast-math: the
/// positions it computes (interest cells, sectors, rewind rays) would then differ between machines.
/// CySkalyr's probe, evaluated inside the CyNodyr library. Worth checking once at start-up, next to
/// cyskalyr::libraryFloatEnvironmentIsStrict() and cyskalyr::floatEnvironmentIsStrict().
[[nodiscard]] bool libraryFloatEnvironmentIsStrict() noexcept;

} // namespace cynodyr
