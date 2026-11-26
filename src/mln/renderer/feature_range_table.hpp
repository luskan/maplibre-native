#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace mln {

// Vertex ranges of features with numeric ids. Entries are added in layout order and sorted once by finish().
class FeatureRangeTable {
public:
    struct Entry {
        uint64_t id;
        uint32_t start;
        uint32_t end;
    };

    void add(uint64_t id, uint32_t start, uint32_t end) { entries.push_back({id, start, end}); }

    // Sorts by id and vertex start and frees the spare capacity.
    void finish() {
        std::ranges::sort(
            entries, [](const Entry& a, const Entry& b) { return a.id < b.id || (a.id == b.id && a.start < b.start); });
        entries.shrink_to_fit();
    }

    // All entries of one id, valid only after finish().
    std::span<const Entry> find(uint64_t id) const {
        const auto range = std::ranges::equal_range(entries, id, {}, &Entry::id);
        return {range.begin(), range.end()};
    }

    std::span<const Entry> all() const { return entries; }
    bool empty() const { return entries.empty(); }
    std::size_t size() const { return entries.size(); }
    std::size_t bytes() const { return entries.capacity() * sizeof(Entry); }

private:
    std::vector<Entry> entries;
};

static_assert(sizeof(FeatureRangeTable::Entry) == 16);

} // namespace mln
