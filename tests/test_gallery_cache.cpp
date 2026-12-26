#include "ui/gallery_cache.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace {
struct Item {
    std::wstring path;
    int modifiedTime = 1;
    int fileSize = 2;
};
struct Entry {
    int itemIndex;
    int modifiedTime = 1;
    int fileSize = 2;
    bool failed = false;
};
using Cache = std::unordered_map<std::wstring, Entry>;

void Refresh(Cache& cache, const std::vector<Item>& items, const std::wstring& highlight = {}) {
    std::unordered_map<std::wstring, const Item*> lookup;
    for (const auto& item : items) lookup.emplace(item.path, &item);
    pellic::RefreshThumbnailIndices(cache, lookup, items.data(),
        [&](const auto& path) { return path == highlight; });
}

auto Previous(Cache& cache, const std::vector<Item>& items, int midpoint) {
    std::unordered_map<std::wstring, int> indices;
    indices.reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) indices.emplace(items[i].path, static_cast<int>(i));
    auto worst = cache.end();
    int distance = -1;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        const auto found = indices.find(it->first);
        const int d = found == indices.end() ? 0x3FFFFFFF : std::abs(found->second - midpoint);
        if (d > distance) {
            distance = d;
            worst = it;
        }
    }
    return worst;
}
} // namespace

int main() {
    Cache cache;
    if (pellic::FarthestThumbnail(cache, 0) != cache.end()) return 1;
    std::vector<Item> items;
    for (int i = 0; i < 10000; ++i) {
        items.push_back({L"Gallery/Capture-" + std::to_wstring(100000 + i) + L".png"});
        if (i >= 9963) cache.emplace(items.back().path, Entry{i});
    }
    cache.at(items.back().path).failed = true;
    for (int mid : {0, 9981, 9999}) {
        if (Previous(cache, items, mid) != pellic::FarthestThumbnail(cache, mid)) return 2;
    }

    using Clock = std::chrono::steady_clock;
    Clock::duration before{}, after{};
    for (int mid = 9963; mid < 10000; ++mid) {
        const auto start = Clock::now();
        const auto expected = Previous(cache, items, mid);
        const auto split = Clock::now();
        const auto actual = pellic::FarthestThumbnail(cache, mid);
        const auto end = Clock::now();
        if (actual != expected) return 3;
        before += split - start;
        after += end - split;
    }
    std::printf("37 victim selections, 10000 items, ns: old %.0f new %.0f\n",
        std::chrono::duration<double, std::nano>(before).count(),
        std::chrono::duration<double, std::nano>(after).count());

    std::reverse(items.begin(), items.end());
    items[1].modifiedTime++;
    items[2].fileSize++;
    items.erase(items.begin() + 4);
    Refresh(cache, items, items[3].path);
    if (cache.size() != 33 || !cache.at(items.front().path).failed) return 4;
    for (const auto& [path, entry] : cache) {
        if (items.at(static_cast<size_t>(entry.itemIndex)).path != path) return 5;
    }
    if (Previous(cache, items, 15) != pellic::FarthestThumbnail(cache, 15)) return 6;
    items.resize(1);
    Refresh(cache, items);
    if (cache.size() != 1 || pellic::FarthestThumbnail(cache, 0) != cache.begin()) return 7;
    Refresh(cache, {});
    return cache.empty() ? 0 : 8;
}
