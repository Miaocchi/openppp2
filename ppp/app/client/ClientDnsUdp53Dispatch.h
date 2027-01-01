#pragma once

/**
 * @file ClientDnsUdp53Dispatch.h
 * @brief Decision helpers for client UDP/53 intercept and tunnel fallback.
 *
 * HandleQuery success consumes the query as a DNS redirect. When HandleQuery
 * fails, the original query may still be tunnelled if the DNS session accepts
 * the datagram. If DNS is not ready, already closed, or the transport rejects
 * the send, the dispatcher must not claim the packet was handled.
 */

namespace ppp {
    namespace app {
        namespace client {
            /**
             * @brief True when a failed UDP/53 intercept can still tunnel the original query.
             */
            inline bool DnsUdp53CanTunnelFallback(
                bool has_controller,
                bool controller_closed,
                bool has_active_session) noexcept {
                return has_controller && !controller_closed && has_active_session;
            }

            /**
             * @brief True when UDP/53 dispatch should report the packet as consumed.
             * @details Successful intercept always consumes. A failed intercept consumes
             *          only when tunnel fallback actually accepted the original query.
             */
            inline bool DnsUdp53ShouldConsume(
                bool handle_query_succeeded,
                bool tunnel_fallback_sent) noexcept {
                return handle_query_succeeded || tunnel_fallback_sent;
            }
        }
    }
}
