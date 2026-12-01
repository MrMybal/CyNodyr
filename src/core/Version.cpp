#include "cynodyr/core/Version.h"

#include <cyskalyr/core/Approx.h>

namespace cynodyr {

bool libraryFloatEnvironmentIsStrict() noexcept {
    return cyskalyr::floatEnvironmentIsStrict();
}

} // namespace cynodyr
