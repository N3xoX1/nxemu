// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/query_cache/pending_results.h"
#include "yuzu_video_core/query_cache/query_base.h"
#include "yuzu_video_core/renderer_metal/mtl_host_results.h"

using VideoCommon::GuestQuery;
using VideoCommon::HostQueryBase;
using VideoCommon::PendingResults;
using VideoCommon::QueryBase;
using VideoCommon::QueryFlagBits;

namespace {
int failures = 0;

void Check(bool value, const char* what) {
    if (!value) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

constexpr DAddr A = 0x10000;

void CheckExtent() {
    PendingResults results;
    results.Add(A, 16, 1, false);
    Check(results.Any(A, 4), "first word");
    Check(results.Any(A + 8, 8), "timestamp");
    Check(results.Any(A + 15, 1), "last byte");
    Check(!results.Any(A + 16, 4), "after the result");
    Check(!results.Any(A - 4, 4), "before the result");
    Check(results.Any(A - 4, 8), "read ending inside the result");
    results.Completed(A, 1);
    Check(!results.Any(A, 16), "written result");

    results.Add(A, 4, 2, false);
    Check(results.Any(A, 4), "short result");
    Check(!results.Any(A + 4, 4), "after a short result");
    results.Completed(A, 2);

    results.Add(8, 16, 3, false);
    Check(results.Any(0, 16), "result near address zero");
}

void CheckReplacedReportStillWritesTimestamp() {
    PendingResults results;
    results.Add(A, 16, 1, false);
    results.Add(A, 4, 2, false);
    results.Replaced(A, 1);
    Check(results.Any(A + 8, 4), "timestamp of a rewritten ordinary report");
    results.Completed(A, 2);
    Check(results.Any(A + 8, 4), "timestamp after the newer report is written");
    results.Completed(A, 1);
    Check(!results.Any(A, 16), "both written");
}

void CheckReplacedHeldPayloadSkipsWrite() {
    PendingResults results;
    results.Add(A, 16, 1, true);
    results.Add(A, 4, 2, false);
    results.Replaced(A, 1);
    Check(!results.Any(A + 8, 4), "timestamp of a rewritten held payload");
    Check(results.Any(A, 4), "newer report");
    results.Completed(A, 1);
    Check(results.Any(A, 4), "skipped write leaves the newer report pending");
    results.Completed(A, 2);
    Check(!results.Any(A, 4), "newer report written");
}

void CheckSameAddressEntries() {
    PendingResults results;
    results.Add(A, 4, 1, false);
    results.Add(A, 4, 2, false);
    results.Completed(A, 2);
    Check(results.Any(A, 4), "other entry at the same address");
    results.Completed(A, 3);
    Check(results.Any(A, 4), "unknown location");
    results.Completed(A, 1);
    Check(!results.Any(A, 4), "all written");
}

void CheckCancelAndByteMask() {
    PendingResults results;
    results.Add(A, 16, 1, false);
    results.Cancel(A, 1);
    Check(!results.Any(A, 16), "cancelled ordinary report removed");

    GuestQuery long_query(true, A, 0x1122334455667788ULL);
    Check(long_query.IsFinalValueSynced(), "GuestQuery starts final-value synced");
    Check(long_query.ReportSize() == 16, "timestamped report is 16 bytes");
    Check(long_query.SkipByteMask() == 0, "initial skip mask is zero");

    Check(!long_query.MaskOverlappingBytes(A - 4, 4), "adjacent before does not overlap");
    Check(!long_query.MaskOverlappingBytes(A + 16, 4), "adjacent after does not overlap");
    Check(long_query.SkipByteMask() == 0, "non-overlapping writes leave mask zero");

    // 4-byte fast payload at offset 0 masks only bytes 0..3; bytes 4..15 remain pending.
    Check(!long_query.MaskOverlappingBytes(A, 4), "4B over 16B is partial");
    Check(long_query.SkipByteMask() == 0x000FU, "bytes 0..3 masked");

    // 4-byte fast payload at offset +8 masks bytes 8..11 (inside timestamp).
    Check(!long_query.MaskOverlappingBytes(A + 8, 4), "offset +8 is still partial");
    Check(long_query.SkipByteMask() == 0x0F0FU, "bytes 0..3 and 8..11 masked");

    // Independent flags do not disturb the 16-bit byte mask.
    long_query.MarkHostSynced();
    long_query.MarkAsyncPublished();
    Check(!long_query.IsPageProtected(), "page not counted yet");
    long_query.MarkPageProtected();
    Check(long_query.IsHostSynced() && long_query.IsAsyncPublished() && long_query.IsPageProtected(),
          "async bits set");
    Check(long_query.HostRange().offset == 4 && long_query.HostRange().size == 4,
          "flags preserve the host range");
    Check(long_query.SkipByteMask() == 0x0F0FU, "flags preserve byte mask");

    // Overwriting full 16 bytes completes the mask.
    Check(long_query.MaskOverlappingBytes(A, 16), "full 16B completes mask");
    Check(long_query.SkipByteMask() == 0xFFFFU, "all 16 bytes masked");

    GuestQuery short_query(false, A, 0xCAFEBABEULL);
    Check(short_query.ReportSize() == 4, "short report is 4 bytes");
    Check(!short_query.MaskOverlappingBytes(A - 2, 4), "partial head overlap on 4B");
    Check(short_query.SkipByteMask() == 0x0003U, "bytes 0..1 masked");
    Check(short_query.MaskOverlappingBytes(A + 2, 4), "tail overlap finishes 4B");
    Check(short_query.SkipByteMask() == 0x000FU, "all 4 bytes masked");

    // R3-06: PendingResults::MaskBytes clears only published bytes while keeping remaining bytes
    // protected until they land or are also masked.
    results.Add(A, 16, 10, false);
    results.MaskBytes(A, 10, A, 4);
    Check(!results.Any(A, 4), "published bytes 0..3 no longer pending");
    Check(results.Any(A + 4, 4), "remaining value bytes 4..7 still pending");
    Check(results.Any(A + 8, 8), "remaining timestamp bytes 8..15 still pending");
    results.MaskBytes(A, 10, A + 8, 8);
    Check(!results.Any(A + 8, 8), "timestamp bytes 8..15 cleared");
    Check(results.Any(A + 4, 4), "bytes 4..7 still pending");
    results.MaskBytes(A, 10, A + 4, 4);
    Check(!results.Any(A, 16), "entry removed once all bytes masked");
}

// A read of a value the guest wrote twice must not wait for the GPU.
void CheckNewestKnownValue() {
    GuestQuery older(true, A, 1);
    GuestQuery newest(true, A, 2);
    Check(newest.HoldsKnownValue(A, 8), "known value");
    Check(newest.HoldsKnownValue(A + 4, 4), "second word of a known value");
    Check(!newest.HoldsKnownValue(A + 8, 8), "a timestamp is not known");
    Check(!newest.HoldsKnownValue(A + 4, 8), "read ending in the timestamp");
    Check(!newest.HoldsKnownValue(A - 4, 8), "read starting before the report");
    Check(newest.ReplacesValueOf(older), "same address and size");

    // Masking the replaced value keeps the timestamp the older report still owes
    Check(!older.MaskOverlappingBytes(A, newest.ValueSize()), "timestamp still owed");
    Check(older.SkipByteMask() == 0x00FFU, "only the value is replaced");
    Check(!older.HoldsKnownValue(A, 8), "a replaced value is no longer the one to read");

    GuestQuery short_report(false, A, 3);
    Check(!short_report.ReplacesValueOf(newest), "a short report leaves half of a long value");
    Check(newest.ReplacesValueOf(short_report), "a long report covers a short one");
    GuestQuery neighbour(false, A + 4, 4);
    Check(!newest.ReplacesValueOf(neighbour), "another start address has no known order");

    HostQueryBase counter(true, A);
    Check(!counter.HoldsKnownValue(A, 8), "pending host counter");
    counter.MarkFinalValueSynced();
    Check(!counter.HoldsKnownValue(A, 8), "host counter before its fence retires");
}

// What the GPU reads in a host buffer: a word a newer report replaced is not copied again.
void CheckHostRange() {
    GuestQuery query(true, A, 0x1122334455667788ULL);
    Check(query.HostRange().offset == 0 && query.HostRange().size == 8, "whole value");
    query.MarkHostReplaced(A + 8, 8);
    query.MarkHostReplaced(A - 4, 4);
    Check(query.HostRange().size == 8, "neighbours replace nothing");
    query.MarkHostReplaced(A, 4);
    Check(query.HostRange().offset == 4 && query.HostRange().size == 4, "high word left");
    Check(query.SkipByteMask() == 0, "guest memory still gets the value");
    query.MarkHostReplaced(A + 4, 4);
    Check(query.HostRange().size == 0, "nothing left");

    GuestQuery high(true, A, 1);
    Check(!high.MaskOverlappingBytes(A + 4, 4), "high word published");
    Check(high.HostRange().offset == 0 && high.HostRange().size == 4, "low word left");

    GuestQuery short_query(false, A, 1);
    Check(short_query.HostRange().offset == 0 && short_query.HostRange().size == 4, "short value");
    short_query.MarkHostReplaced(A, 8);
    Check(short_query.HostRange().size == 0, "short value replaced");
}

// Copies of one batch run in any order: they must be disjoint and give what an ordered copy gives.
void CheckHostResultOrder() {
    std::mt19937 random{1057};
    for (uint32_t round = 0; round < 20000; ++round) {
        uint8_t expected[40]{};
        uint8_t actual[40]{};
        std::vector<Metal::HostResult> results(random() % 7);
        for (Metal::HostResult& result : results) {
            result.address = A + random() % 32;
            result.size = 1 + random() % 8;
            result.source_offset = static_cast<uint32_t>(random() % 1000);
            result.value = (uint64_t{random()} << 32) | random();
            std::memcpy(expected + (result.address - A), &result.value, result.size);
        }
        const std::vector<Metal::HostResult> ordered = results;
        Metal::KeepNewestBytes(results);
        bool written[40]{};
        bool disjoint = true;
        bool same_source = true;
        for (const Metal::HostResult& part : results) {
            std::memcpy(actual + (part.address - A), &part.value, part.size);
            bool found = false;
            for (const Metal::HostResult& result : ordered) {
                found |= part.address >= result.address &&
                         part.address + part.size <= result.address + result.size &&
                         part.source_offset - result.source_offset == part.address - result.address;
            }
            same_source &= found;
            for (uint32_t byte = 0; byte < part.size; ++byte) {
                bool& seen = written[part.address - A + byte];
                disjoint &= !seen;
                seen = true;
            }
        }
        if (!disjoint || !same_source || std::memcmp(expected, actual, sizeof(actual)) != 0) {
            Check(false, "disjoint copies that keep the newest bytes");
            return;
        }
    }
}
} // namespace

int main() {
    CheckExtent();
    CheckReplacedReportStillWritesTimestamp();
    CheckReplacedHeldPayloadSkipsWrite();
    CheckSameAddressEntries();
    CheckCancelAndByteMask();
    CheckNewestKnownValue();
    CheckHostRange();
    CheckHostResultOrder();
    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::puts("PASS: pending query results");
    return EXIT_SUCCESS;
}
