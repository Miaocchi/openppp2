#define BOOST_TEST_MODULE policy_v2_packet_gate_test
#include <boost/test/included/unit_test.hpp>

#include <ppp/app/client/policy/PolicyPacketGate.h>

namespace policy = ppp::app::client::policy;

BOOST_AUTO_TEST_CASE(policy_v2_consumes_ipv6_as_fail_closed_block) {
    // Policy v2 documents ipv6:block as the only supported mode. Raw IPv6 is
    // consumed while client.policy is present so it cannot bypass the gate.
    BOOST_TEST(policy::ConsumeIpv6WhenPolicyV2(true));
    BOOST_TEST(!policy::ConsumeIpv6WhenPolicyV2(false));
}

BOOST_AUTO_TEST_CASE(policy_v2_consumes_ipv4_until_business_gate_opens) {
    BOOST_TEST(policy::ConsumeIpv4UntilBusinessAllowed(false));
    BOOST_TEST(!policy::ConsumeIpv4UntilBusinessAllowed(true));
}
