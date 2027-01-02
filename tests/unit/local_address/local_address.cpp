// SPDX-License-Identifier: GPL-2.0-or-later
// A lookup of a service without a host gives a local address: the one to connect to, or with AI_PASSIVE
// the one to listen on (getaddrinfo in POSIX). No name is looked up, so this needs no Internet access.

#include <cstdio>

#include "common/expected.h"
#include "core/internal_network/network.h"

int main() {
    int failures{};
    const auto check{[&](bool ok, const char* label) {
        if (!ok) {
            ++failures;
            std::printf("FAIL: %s\n", label);
        }
    }};
    const Network::NetworkInstance instance;
    const auto matches{[](const auto& result, const Network::IPv4Address& ip) {
        return result.has_value() && !result->empty() && result->front().addr.ip == ip &&
               result->front().addr.portno == 8080;
    }};
    check(matches(Network::GetAddressInfo("", "8080"), {127, 0, 0, 1}), "no host gives this machine");
    check(matches(Network::GetAddressInfo("", "8080", true), {0, 0, 0, 0}), "a passive lookup gives any address");
    check(matches(Network::GetAddressInfo("10.1.2.3", "8080", true), {10, 1, 2, 3}), "a numeric host is kept");
    if (failures == 0) {
        std::printf("local address: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
