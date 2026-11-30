#include <cynodyr/core/NetSerializer.h>

namespace cynodyr {

namespace {
[[nodiscard]] inline std::uint8_t baseAt(std::span<const std::uint8_t> baseline, std::size_t i) noexcept {
    return i < baseline.size() ? baseline[i] : std::uint8_t{0};
}
} // namespace

void XorDeltaSerializer::encodeDelta(TypeId, std::span<const std::uint8_t> baseline,
                                     std::span<const std::uint8_t> current, ByteWriter &out) const {
    // Layout: varU(size), then (varU zeroRun, varU literalLength, literal XOR bytes) until `size`.
    const std::size_t n = current.size();
    out.varU(n);
    std::size_t i = 0;
    while (i < n) {
        std::size_t zeros = 0;
        while (i + zeros < n && current[i + zeros] == baseAt(baseline, i + zeros)) {
            ++zeros;
        }
        i += zeros;
        // A literal run ends at the first pair of unchanged bytes: a single one is cheaper inline.
        std::size_t literal = 0;
        while (i + literal < n) {
            const bool same0 = current[i + literal] == baseAt(baseline, i + literal);
            const bool same1 =
                i + literal + 1 < n && current[i + literal + 1] == baseAt(baseline, i + literal + 1);
            if (same0 && (same1 || i + literal + 1 == n)) {
                break;
            }
            ++literal;
        }
        out.varU(zeros);
        out.varU(literal);
        for (std::size_t k = 0; k < literal; ++k) {
            out.u8(static_cast<std::uint8_t>(current[i + k] ^ baseAt(baseline, i + k)));
        }
        i += literal;
    }
}

bool XorDeltaSerializer::decodeDelta(TypeId, std::span<const std::uint8_t> baseline, ByteReader &in,
                                     std::vector<std::uint8_t> &out, std::size_t maxSize) const {
    const std::uint64_t size = in.varU();
    if (!in.ok() || size > maxSize) {
        return false;
    }
    const std::size_t n = static_cast<std::size_t>(size);
    out.assign(n, 0);
    for (std::size_t k = 0; k < n && k < baseline.size(); ++k) {
        out[k] = baseline[k];
    }
    std::size_t i = 0;
    while (i < n) {
        const std::uint64_t zeros = in.varU();
        const std::uint64_t literal = in.varU();
        if (!in.ok() || zeros > n - i || literal > n - i - zeros || (zeros == 0 && literal == 0)) {
            return false;
        }
        i += static_cast<std::size_t>(zeros);
        const auto bytes = in.raw(static_cast<std::size_t>(literal));
        if (!in.ok()) {
            return false;
        }
        for (std::size_t k = 0; k < bytes.size(); ++k) {
            out[i + k] = static_cast<std::uint8_t>(out[i + k] ^ bytes[k]);
        }
        i += bytes.size();
    }
    return true;
}

const INetSerializer &defaultNetSerializer() noexcept {
    static const XorDeltaSerializer instance;
    return instance;
}

} // namespace cynodyr
