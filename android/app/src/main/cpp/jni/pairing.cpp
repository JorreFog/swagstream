#include "pairing.h"

namespace swag::android {

#ifndef SWAG_HAVE_COMMON
Pairing* Pairing::start(const std::string&, int, const uint8_t*, const std::string&, std::string* err) {
    if (err) *err = "this build has no protocol core (common/ not present yet)";
    return nullptr;
}
#endif

}  // namespace swag::android
