// SPDX-License-Identifier: GPL-2.0-or-later
#include <cstdio>
#include <cstdlib>
#include "yuzu_video_core/address_types.h"
#include "yuzu_video_core/query_cache/pending_results.h"
#include "yuzu_video_core/query_cache/query_base.h"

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
    long_query.MarkAsyncRewritten();
    long_query.MarkAsyncPublished();
    Check(long_query.IsAsyncRewritten() && long_query.IsAsyncPublished(), "async bits set");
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
} // namespace

int main() {
    CheckExtent();
    CheckReplacedReportStillWritesTimestamp();
    CheckReplacedHeldPayloadSkipsWrite();
    CheckSameAddressEntries();
    CheckCancelAndByteMask();
    CheckNewestKnownValue();
    if (failures != 0) {
        return EXIT_FAILURE;
    }
    std::puts("PASS: pending query results");
    return EXIT_SUCCESS;
}
