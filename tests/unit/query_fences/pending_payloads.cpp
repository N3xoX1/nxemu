// SPDX-License-Identifier: GPL-2.0-or-later

// Semaphore values recorded on the host queue but not written to guest memory yet.

#include <cstdio>

#include "yuzu_video_core/query_cache/pending_payloads.h"

int main() {
    unsigned failures{};
    const auto check = [&](bool ok, const char* label) {
        if (!ok) {
            ++failures;
            std::fprintf(stderr, "FAIL: %s\n", label);
        }
    };
    VideoCommon::PendingPayloads payloads;
    check(!payloads.Find(0x1000), "nothing is pending at first");
    const uint64_t first = payloads.Add(0x1000, 1);
    const uint64_t second = payloads.Add(0x1000, 2);
    const uint64_t other = payloads.Add(0x2000, 7);
    check(payloads.Find(0x1000) == 2U, "the last release wins");
    check(payloads.Find(0x2000) == 7U, "addresses are independent");
    check(!payloads.Find(0x1004), "only the exact address matches");
    payloads.Retire(first);
    check(payloads.Find(0x1000) == 2U, "an older write does not retire the last release");
    payloads.Retire(second);
    check(!payloads.Find(0x1000), "a value in guest memory is not pending");
    payloads.Retire(second);
    check(payloads.Find(0x2000) == 7U, "retiring twice changes nothing");
    payloads.Retire(other);
    check(!payloads.Find(0x2000), "nothing is left");
    return failures ? 1 : 0;
}
