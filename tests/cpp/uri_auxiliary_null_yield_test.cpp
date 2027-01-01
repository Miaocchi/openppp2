#define BOOST_TEST_MODULE uri_auxiliary_null_yield_test
#include <boost/test/included/unit_test.hpp>

#include <ppp/auxiliary/UriAuxiliary.h>
#include <ppp/coroutines/YieldContext.h>

BOOST_AUTO_TEST_CASE(parse_numeric_uri_with_null_yield_pointer) {
    ppp::string hostname;
    ppp::string address;
    ppp::string path;
    ppp::string server;
    int port = 0;
    ppp::auxiliary::UriAuxiliary::ProtocolType protocol =
        ppp::auxiliary::UriAuxiliary::ProtocolType_PPP;

    // RemoteEndpointLoader::Apply resolves the server with a null YieldContext*.
    // The pointer overload must parse a numeric endpoint without binding a reference.
    ppp::coroutines::YieldContext* y = nullptr;
    server = ppp::auxiliary::UriAuxiliary::Parse(
        "tcp://192.0.2.10:20000", hostname, address, path, port, protocol, y);

    BOOST_REQUIRE(!server.empty());
    BOOST_TEST(hostname == "192.0.2.10");
    BOOST_TEST(address == "192.0.2.10");
    BOOST_TEST(port == 20000);
    BOOST_TEST(path == "/");
}

BOOST_AUTO_TEST_CASE(parse_numeric_uri_with_null_yield_and_absolute_output) {
    ppp::string hostname;
    ppp::string address;
    ppp::string path;
    ppp::string abs;
    int port = 0;
    ppp::auxiliary::UriAuxiliary::ProtocolType protocol =
        ppp::auxiliary::UriAuxiliary::ProtocolType_PPP;
    ppp::coroutines::YieldContext* y = nullptr;

    const ppp::string server = ppp::auxiliary::UriAuxiliary::Parse(
        "tcp://192.0.2.11:20001", hostname, address, path, port, protocol, &abs, y, false);

    BOOST_REQUIRE(!server.empty());
    BOOST_TEST(address == "192.0.2.11");
    BOOST_TEST(port == 20001);
    BOOST_TEST(!abs.empty());
}
