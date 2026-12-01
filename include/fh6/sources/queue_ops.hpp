#pragma once

// Pure index arithmetic for reordering a play queue while one entry is the
// current track. Header-only so the unit test can exercise it without a
// source, a worker or any process.

#include <cstddef>
#include <iterator>
#include <utility>
#include <vector>

namespace fh6::sources::queue_ops {

// Where the entry that sat at `i` ends up after moving the entry at `from` to
// `to` (array splice semantics: erase at `from`, then insert at `to`).
// Preconditions: from, to and i are valid indices of the same queue.
constexpr std::size_t moved_index(std::size_t i, std::size_t from, std::size_t to) noexcept {
    if (i == from) return to;
    std::size_t j = i;
    if (from < j) --j; // erase shifted it left
    if (to <= j) ++j;  // insert shifted it right
    return j;
}

// Splice-move one entry. False (and no change) when an index is out of range.
template <class T> bool move_entry(std::vector<T>& v, std::size_t from, std::size_t to) {
    if (from >= v.size() || to >= v.size()) return false;
    if (from == to) return true;
    T item = std::move(v[from]);
    v.erase(v.begin() + static_cast<std::ptrdiff_t>(from));
    v.insert(v.begin() + static_cast<std::ptrdiff_t>(to), std::move(item));
    return true;
}

// Target index for "play next": the entry at `index` should land directly
// after the current entry at `cursor`. Entries before the cursor shift the
// cursor left when erased, so the target differs from cursor + 1 there.
// Returns `index` itself when it is the current entry (nothing to do).
constexpr std::size_t play_next_target(std::size_t index, std::size_t cursor,
                                       std::size_t size) noexcept {
    if (size == 0 || index == cursor) return index;
    std::size_t to = index < cursor ? cursor : cursor + 1;
    if (to >= size) to = size - 1;
    return to;
}

} // namespace fh6::sources::queue_ops
