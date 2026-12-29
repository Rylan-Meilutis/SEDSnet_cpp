// Port of src/router/services_state.rs: the managed-type registry and its
// lock-free membership filter.
#include "small_map.hpp"
#include "router.hpp"

namespace sedsnet::router {

ManagedTypes ManagedTypes::make(std::shared_ptr<std::atomic<uint32_t>> filter) {
    filter->store(0, std::memory_order_release);
    ManagedTypes out;
    out.filter_ = std::move(filter);
    return out;
}

ManagedTypes::ManagedTypes(const ManagedTypes& other)
    : set_(other.set_), filter_(std::make_shared<std::atomic<uint32_t>>(0)) {}

ManagedTypes& ManagedTypes::operator=(const ManagedTypes& other) {
    if (this != &other) {
        set_ = other.set_;
        filter_ = std::make_shared<std::atomic<uint32_t>>(0);
    }
    return *this;
}

void ManagedTypes::publish() const {
    uint32_t bits = 0;
    for (uint32_t ty : set_) bits |= filter_bit(ty);
    filter_->store(bits, std::memory_order_release);
}

bool ManagedTypes::insert(uint32_t ty) {
    const bool inserted = set_.insert(ty).second;
    publish();
    return inserted;
}

bool ManagedTypes::remove(uint32_t ty) {
    const bool removed = set_.erase(ty) != 0;
    publish();
    return removed;
}

void ManagedTypes::clear() {
    set_.clear();
    publish();
}

#if SEDSNET_FEATURE_STD
void ManagedTypes::swap_set(OrdSet<uint32_t>& other) {
    std::swap(set_, other);
    publish();
}
#endif

}  // namespace sedsnet::router
