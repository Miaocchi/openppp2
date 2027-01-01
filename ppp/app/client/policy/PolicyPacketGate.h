#pragma once

/**
 * @file PolicyPacketGate.h
 * @brief Fail-closed packet gates used while Policy v2 is configured.
 *
 * Policy v2 currently supports only `ipv6: block`. Raw IPv6 that arrives while
 * `client.policy` is present is consumed and dropped so it cannot leak onto a
 * path that Policy v2 does not evaluate.
 *
 * Until the Policy v2 business gate opens, IPv4 packets are likewise consumed
 * rather than forwarded without a published snapshot.
 */

namespace ppp {
    namespace app {
        namespace client {
            namespace policy {
                /**
                 * @brief Consume IPv4 while Policy v2 is active and business traffic is closed.
                 * @return true when the packet must be swallowed by the fail-closed gate.
                 */
                inline bool ConsumeIpv4UntilBusinessAllowed(bool business_allowed) noexcept {
                    return !business_allowed;
                }

                /**
                 * @brief Consume raw IPv6 whenever Policy v2 is configured (`ipv6: block`).
                 * @return true when the packet must be swallowed by the fail-closed gate.
                 */
                inline bool ConsumeIpv6WhenPolicyV2(bool has_policy_v2) noexcept {
                    return has_policy_v2;
                }
            }
        }
    }
}
