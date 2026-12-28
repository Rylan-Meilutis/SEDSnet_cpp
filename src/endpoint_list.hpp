// Port of src/endpoint_list.rs: sorted, deduplicated endpoint lists for
// routing decisions (up to four endpoints inline).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "config/ids.hpp"
#include "small_sort.hpp"

namespace sedsnet {

class EndpointList {
public:
    static constexpr size_t INLINE = 4;

    EndpointList() = default;

    /// `collected`: the endpoints in order, duplicates kept.
    template <class Range>
    static EndpointList collected(const Range& iter) {
        EndpointList list;
        for (DataEndpoint ep : iter) list.push(ep);
        return list;
    }

    /// `sorted_unique`: sorted ascending, duplicates removed.
    template <class Range>
    static EndpointList sorted_unique(const Range& iter) {
        EndpointList list = collected(iter);
        std::span<DataEndpoint> values = list.as_mut_slice();
        small_sort::sort(values);
        size_t kept = 0;
        for (size_t i = 0; i < values.size(); ++i) {
            if (kept == 0 || values[i] != values[kept - 1]) {
                values[kept] = values[i];
                kept += 1;
            }
        }
        list.truncate(kept);
        return list;
    }

    void push(DataEndpoint ep) {
        if (!heap_mode_ && len_ < INLINE) {
            eps_[len_] = ep;
            len_ += 1;
        } else if (!heap_mode_) {
            heap_.reserve(INLINE * 2);
            heap_.assign(eps_.begin(), eps_.begin() + len_);
            heap_.push_back(ep);
            heap_mode_ = true;
        } else {
            heap_.push_back(ep);
        }
    }

    std::span<const DataEndpoint> as_slice() const {
        if (heap_mode_) return std::span<const DataEndpoint>(heap_);
        return std::span<const DataEndpoint>(eps_.data(), len_);
    }
    operator std::span<const DataEndpoint>() const { return as_slice(); }  // NOLINT
    const DataEndpoint* begin() const { return as_slice().data(); }
    const DataEndpoint* end() const { return as_slice().data() + as_slice().size(); }
    size_t size() const { return as_slice().size(); }
    bool empty() const { return size() == 0; }
    DataEndpoint operator[](size_t i) const { return as_slice()[i]; }

private:
    void truncate(size_t keep) {
        if (heap_mode_) {
            if (heap_.size() > keep) heap_.resize(keep);
        } else if (len_ > keep) {
            len_ = static_cast<uint8_t>(keep);
        }
    }
    std::span<DataEndpoint> as_mut_slice() {
        if (heap_mode_) return std::span<DataEndpoint>(heap_);
        return std::span<DataEndpoint>(eps_.data(), len_);
    }

    bool heap_mode_ = false;
    uint8_t len_ = 0;
    std::array<DataEndpoint, INLINE> eps_{};
    std::vector<DataEndpoint> heap_;
};

}  // namespace sedsnet
