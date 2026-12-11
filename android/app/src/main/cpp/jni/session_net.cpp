// Protocol session on top of common/ (PROTOCOL.md). Until common/ lands this only reports that it is missing.
#include "session.h"

namespace swag::android {

#ifndef SWAG_HAVE_COMMON
std::unique_ptr<Session> make_protocol_session(const ConnectParams&, std::string* err) {
    if (err) *err = "this build has no protocol core (common/ not present yet)";
    return nullptr;
}
#endif

}  // namespace swag::android
