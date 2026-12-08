// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef VULKAN
layout(push_constant) uniform PushConstants {
    uint min_accumulation_base;
    uint max_accumulation_base;
    uint accumulation_limit;
    uint buffer_offset;
};
#else
layout(location = 0) uniform uint min_accumulation_base;
layout(location = 1) uniform uint max_accumulation_base;
layout(location = 2) uniform uint accumulation_limit;
layout(location = 3) uniform uint buffer_offset;
#endif

#define QUERIES_PER_INVOC 2048
layout(local_size_x = QUERIES_PER_INVOC / LOCAL_RESULTS) in;

layout(std430, binding = 0) readonly buffer InputSamples {
    uvec2 input_data[];
};

layout(std430, binding = 1) coherent buffer PrefixResults {
    uvec2 output_data[];
};

layout(std430, binding = 2) coherent buffer AccumulatedSamples {
    uvec2 accumulated_data;
};

shared uvec2 lane_totals[gl_WorkGroupSize.x];

#ifdef QUERY_SCAN_CHECK_BOUNDS
layout(std430, binding = 3) buffer OutOfRangeAccesses {
    uint out_of_range;
};

bool CheckIndex(uint index, uint count) {
    if (index >= count) {
        atomicAdd(out_of_range, 1u);
        return false;
    }
    return true;
}

uvec2 LoadInput(uint index) {
    return CheckIndex(index, uint(input_data.length())) ? input_data[index] : uvec2(0);
}

uvec2 LoadOutput(uint index) {
    return CheckIndex(index, uint(output_data.length())) ? output_data[index] : uvec2(0);
}

uvec2 LoadLaneTotal(uint index) {
    return CheckIndex(index, gl_WorkGroupSize.x) ? lane_totals[index] : uvec2(0);
}

void StoreOutput(uint index, uvec2 value) {
    if (CheckIndex(index, uint(output_data.length()))) {
        output_data[index] = value;
    }
}

void StoreLaneTotal(uint index, uvec2 value) {
    if (CheckIndex(index, gl_WorkGroupSize.x)) {
        lane_totals[index] = value;
    }
}
#else
#define LoadInput(index) input_data[index]
#define LoadOutput(index) output_data[index]
#define LoadLaneTotal(index) lane_totals[index]
#define StoreOutput(index, value) output_data[index] = value
#define StoreLaneTotal(index, value) lane_totals[index] = value
#endif

uvec2 AddUint64(uvec2 lhs, uvec2 rhs) {
    uint carry;
    uint low = uaddCarry(lhs.x, rhs.x, carry);
    return uvec2(low, lhs.y + rhs.y + carry);
}

uvec2 SubUint64(uvec2 lhs, uvec2 rhs) {
    uint borrow;
    uint low = usubBorrow(lhs.x, rhs.x, borrow);
    return uvec2(low, lhs.y - rhs.y - borrow);
}

uvec2 LoadSample(uint local_slot) {
    return local_slot <= accumulation_limit ? LoadInput(buffer_offset + local_slot) : uvec2(0);
}

void LoadLanePrefixes(uint first_slot, out uvec2 results[LOCAL_RESULTS]) {
    results[0] = LoadSample(first_slot);
    for (uint i = 1; i < LOCAL_RESULTS; ++i) {
        results[i] = AddUint64(results[i - 1], LoadSample(first_slot + i));
    }
}

uvec2 WorkgroupPrefixBase(uint lane, uvec2 lane_total) {
    StoreLaneTotal(lane, lane_total);
    barrier();

    for (uint width = 1; width < gl_WorkGroupSize.x; width *= 2) {
        if (lane < gl_WorkGroupSize.x / 2) {
            const uint mask = width - 1;
            const uint left = (lane & ~mask) * 2 + mask;
            const uint right = left + 1 + (lane & mask);
            StoreLaneTotal(right, AddUint64(LoadLaneTotal(left), LoadLaneTotal(right)));
        }
        barrier();
    }
    return SubUint64(LoadLaneTotal(lane), lane_total);
}

void WritePrefixes(uint first_slot, uvec2 results[LOCAL_RESULTS], uvec2 workgroup_base) {
    const uvec2 initial = accumulated_data;
    uvec2 base_before_reset = initial;
    uvec2 base_after_reset = uvec2(0);
    if (buffer_offset != 0) {
        const uvec2 previous = LoadOutput(buffer_offset - 1);
        if (buffer_offset <= min_accumulation_base) {
            base_before_reset = previous;
            base_after_reset = SubUint64(previous, initial);
        } else {
            base_after_reset = previous;
        }
    }

    base_before_reset = AddUint64(base_before_reset, workgroup_base);
    base_after_reset = AddUint64(base_after_reset, workgroup_base);
    for (uint i = 0; i < LOCAL_RESULTS; ++i) {
        const uint local_slot = first_slot + i;
        if (local_slot <= accumulation_limit) {
            const uint slot = buffer_offset + local_slot;
            const uvec2 base = slot < min_accumulation_base ? base_before_reset : base_after_reset;
            StoreOutput(slot, AddUint64(results[i], base));
        }
    }

    const uint end = buffer_offset + accumulation_limit + 1;
    const uint count = uint(output_data.length());
    if (end == count) {
        memoryBarrierBuffer();
        barrier();
        if (gl_LocalInvocationID.x == 0) {
            const uint reset = min(max_accumulation_base, count);
            uvec2 total = LoadOutput(count - 1);
            if (end > min_accumulation_base && reset != 0) {
                total = SubUint64(total, LoadOutput(reset - 1));
            }
            accumulated_data = total;
        }
    }
}
