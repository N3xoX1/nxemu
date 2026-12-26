// SPDX-License-Identifier: GPL-3.0-or-later
// Eden-Lun aef4efa4c, method class names adapted for the fixture.
template<typename Func>
void Eden::ForEachImageInRegion(DAddr cpu_addr, size_t size, Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    if (size == 0) [[unlikely]] {
        return;
    }
    const uint64_t page_start = cpu_addr >> YUZU_PAGEBITS;
    const uint64_t page_end = (cpu_addr + size - 1) >> YUZU_PAGEBITS;
    if (page_start == page_end) {
        const auto it = page_table.find(page_start);
        if (it == page_table.end()) {
            return;
        }
        for (const ImageMapId map_id : it->second) {
            ImageMapView& map = slot_map_views[map_id];
            if (!map.Overlaps(cpu_addr, size)) {
                continue;
            }
            Image& image = slot_images[map.image_id];
            if constexpr (BOOL_BREAK) {
                if (func(map.image_id, image)) {
                    return;
                }
            } else {
                func(map.image_id, image);
            }
        }
        return;
    }
    boost::container::small_vector<ImageId, 32> images;
    boost::container::small_vector<ImageMapId, 32> maps;
    ForEachCPUPage(cpu_addr, size, [this, &images, &maps, cpu_addr, size, func](uint64_t page) {
        const auto it = page_table.find(page);
        if (it == page_table.end()) {
            if constexpr (BOOL_BREAK) {
                return false;
            } else {
                return;
            }
        }
        for (const ImageMapId map_id : it->second) {
            ImageMapView& map = slot_map_views[map_id];
            if (map.picked) {
                continue;
            }
            if (!map.Overlaps(cpu_addr, size)) {
                continue;
            }
            map.picked = true;
            maps.push_back(map_id);
            Image& image = slot_images[map.image_id];
            if (True(image.flags & ImageFlagBits::Picked)) {
                continue;
            }
            image.flags |= ImageFlagBits::Picked;
            images.push_back(map.image_id);
            if constexpr (BOOL_BREAK) {
                if (func(map.image_id, image)) {
                    return true;
                }
            } else {
                func(map.image_id, image);
            }
        }
        if constexpr (BOOL_BREAK) {
            return false;
        }
    });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
    for (const ImageMapId map_id : maps) {
        slot_map_views[map_id].picked = false;
    }
}

template<typename Func>
void Eden::ForEachImageInRegionGPU(size_t as_id, GPUVAddr gpu_addr, size_t size,
                                              Func&& func) {
    using FuncReturn = typename std::invoke_result<Func, ImageId, Image&>::type;
    constexpr bool BOOL_BREAK = std::is_same_v<FuncReturn, bool>;
    boost::container::small_vector<ImageId, 8> images;
    auto storage_id = getStorageID(as_id);
    if (!storage_id) {
        return;
    }
    auto& gpu_page_table = gpu_page_table_storage[*storage_id * 2];
    if (size == 0) [[unlikely]] {
        return;
    }
    const uint64_t page_start = gpu_addr >> YUZU_PAGEBITS;
    const uint64_t page_end = (gpu_addr + size - 1) >> YUZU_PAGEBITS;
    if (page_start == page_end) {
        const auto it = gpu_page_table.find(page_start);
        if (it == gpu_page_table.end()) {
            return;
        }
        for (const ImageId image_id : it->second) {
            Image& image = slot_images[image_id];
            if (!image.OverlapsGPU(gpu_addr, size)) {
                continue;
            }
            if constexpr (BOOL_BREAK) {
                if (func(image_id, image)) {
                    return;
                }
            } else {
                func(image_id, image);
            }
        }
        return;
    }
    ForEachGPUPage(gpu_addr, size,
                   [this, &gpu_page_table, &images, gpu_addr, size, func](uint64_t page) {
                       const auto it = gpu_page_table.find(page);
                       if (it == gpu_page_table.end()) {
                           if constexpr (BOOL_BREAK) {
                               return false;
                           } else {
                               return;
                           }
                       }
                       for (const ImageId image_id : it->second) {
                           Image& image = slot_images[image_id];
                           if (True(image.flags & ImageFlagBits::Picked)) {
                               continue;
                           }
                           if (!image.OverlapsGPU(gpu_addr, size)) {
                               continue;
                           }
                           image.flags |= ImageFlagBits::Picked;
                           images.push_back(image_id);
                           if constexpr (BOOL_BREAK) {
                               if (func(image_id, image)) {
                                   return true;
                               }
                           } else {
                               func(image_id, image);
                           }
                       }
                       if constexpr (BOOL_BREAK) {
                           return false;
                       }
                   });
    for (const ImageId image_id : images) {
        slot_images[image_id].flags &= ~ImageFlagBits::Picked;
    }
}
