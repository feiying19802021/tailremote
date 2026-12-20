#pragma once

#include <string>

namespace tv {

// EasyTier presence on Windows, observed from an externally provisioned
// easytier-core (service/installer join via --config-server). Counterpart of
// linux tr_easytier / macOS ETAccess: observation only. The network name and
// secret come from the config server (visible in `node info` output) and are
// used solely to derive the network-wide share token for the Direct token
// pipeline; they are never stored or served.
struct EasyTierState {
    bool present = false;      // core seen with a virtual IPv4 this cycle
    bool authEnabled = false;  // share token accepted on the Direct port
    std::string self;          // bare virtual IPv4
    std::string hostname;
    std::string shareToken;    // 6 Crockford chars, empty when not derived
};

// Runs easytier-cli (`-o json node info`) from PATH / Program Files\EasyTier /
// next to the host executable. Returns true when a usable core was observed
// and fully replaces `out`; on failure leaves `out` untouched.
bool refreshEasyTier(EasyTierState& out);

} // namespace tv
