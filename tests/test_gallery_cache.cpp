#include "ui/gallery_cache.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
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

constexpr int kSelections = 37;
constexpr int kBatches = 8;
constexpr int kPairs = 7;
using Trace = std::array<int, kSelections * kBatches>;

// Keep construction outside the timed region. Reinsert the evicted entry to
// simulate a repeated request while keeping the candidate set identical.
template<bool Legacy, bool Reinsert>
double Measure(const Cache& initial, const std::vector<Item>& items, Trace& trace) {
    Cache cache = initial;
    const int first = static_cast<int>(items.size()) - kSelections;
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    for (int i = 0; i < kBatches * kSelections; ++i) {
        const int mid = first + i % kSelections;
        const auto victim = Legacy ? Previous(cache, items, mid) : pellic::FarthestThumbnail(cache, mid);
        const int index = victim->second.itemIndex;
        trace[i] = index;
        if constexpr (Reinsert) {
            const Entry entry = victim->second;
            cache.erase(victim);
            cache.emplace(items[index].path, entry);
        }
    }
    const auto elapsed = Clock::now() - start;
    return std::chrono::duration<double, std::micro>(elapsed).count() / kBatches;
}

template<bool Reinsert>
bool Compare(const Cache& cache, const std::vector<Item>& items) {
    std::array<double, kPairs> before{}, after{};
    for (int pair = 0; pair < kPairs; ++pair) {
        Trace expected{}, actual{};
        auto oldRun = [&] { before[pair] = Measure<true, Reinsert>(cache, items, expected); };
        auto newRun = [&] { after[pair] = Measure<false, Reinsert>(cache, items, actual); };
        if (pair % 2 == 0) {
            oldRun();
            newRun();
        } else {
            newRun();
            oldRun();
        }
        if (expected != actual) return false;
    }
    std::sort(before.begin(), before.end());
    std::sort(after.begin(), after.end());
    std::printf("%zu items, %s, median us per %d calls (%d pairs, %d batches): old %.3f new %.3f\n",
        items.size(), Reinsert ? "select+erase+reinsert" : "select",
        kSelections, kPairs, kBatches, before[kPairs / 2], after[kPairs / 2]);
    return true;
}

bool Benchmark(int count) {
    std::vector<Item> items;
    Cache cache;
    for (int i = 0; i < count; ++i) {
        items.push_back({L"Gallery/Capture-" + std::to_wstring(100000 + i) + L".png"});
        if (i >= count - kSelections) cache.emplace(items.back().path, Entry{i});
    }
    return Compare<false>(cache, items) && Compare<true>(cache, items);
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

    // The two endpoints are equally distant. The first in iteration order wins.
    const auto firstEndpoint = std::find_if(cache.begin(), cache.end(), [](const auto& pair) {
        return pair.second.itemIndex == 9963 || pair.second.itemIndex == 9999;
    });
    if (pellic::FarthestThumbnail(cache, 9981) != firstEndpoint) return 3;
    if (std::getenv("PELLIC_BENCH_GALLERY")) {
        for (int count : {37, 1000, 10000}) {
            if (!Benchmark(count)) return 9;
        }
    }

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
