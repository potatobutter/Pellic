#pragma once

#include <cstdlib>

namespace pellic {

// byPath points into the freshly sorted list. Only cached items retain indices.
template<class Cache, class Lookup, class Item, class Highlighted>
void RefreshThumbnailIndices(Cache& cache, const Lookup& byPath, const Item* first, Highlighted highlighted) {
    for (auto it = cache.begin(); it != cache.end();) {
        const auto found = byPath.find(it->first);
        if (found == byPath.end() ||
            found->second->modifiedTime != it->second.modifiedTime ||
            found->second->fileSize != it->second.fileSize ||
            highlighted(it->first)) {
            it = cache.erase(it);
        } else {
            it->second.itemIndex = static_cast<int>(found->second - first);
            ++it;
        }
    }
}

template<class Cache>
auto FarthestThumbnail(Cache& cache, int midpoint) {
    auto worst = cache.end();
    int distance = -1;
    for (auto it = cache.begin(); it != cache.end(); ++it) {
        const int d = std::abs(it->second.itemIndex - midpoint);
        if (d > distance) {
            distance = d;
            worst = it;
        }
    }
    return worst;
}

} // namespace pellic
