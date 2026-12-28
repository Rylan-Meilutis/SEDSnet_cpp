// Port of src/router/admission.rs.
#include "router.hpp"

namespace sedsnet::router {

#if SEDSNET_FEATURE_STD || SEDSNET_FEATURE_FAIR_ADMISSION

void summary_loads(const QueueSummaries& summaries, admission_fairness::Loads& loads) {
    for (const auto& entry : summaries) {
        const queue::BulkSummary& summary = entry.first;
        if (summary.owner.has_value()) {
            loads.record_run(*summary.owner, summary.bytes, summary.count);
        }
    }
}

BulkVictimScan summary_victim_scan(uint32_t owner, const QueueSummaries& summaries) {
    BulkVictimScan scan;
    for (size_t queue = 0; queue < summaries.size(); ++queue) {
        const queue::BulkSummary& summary = summaries[queue].first;
        const auto& best = summaries[queue].second;
        if (summary.owner != std::optional<uint32_t>(owner)) {
            continue;
        }
        scan.any[queue] = best;
        scan.count += summary.count;
        const std::optional<uint32_t> stream =
            summary.stream != UINT64_MAX ? std::optional<uint32_t>(static_cast<uint32_t>(summary.stream))
                                         : std::nullopt;
        if (!scan.first_stream.has_value()) {
            scan.first_stream = stream;
        } else {
            scan.one_stream = scan.one_stream && (*scan.first_stream == stream);
        }
        scan.one_stream = scan.one_stream && summary.uniform;
    }
    return scan;
}

std::array<std::optional<queue::BulkSummary>, 2> scan_bulk_loads(std::array<std::span<const queue::ItemTag>, 4> runs,
                                                                 uint8_t priority, admission_fairness::Loads& loads) {
    uint32_t run_owner = 0;
    size_t run_bytes = 0;
    size_t run_count = 0;
    std::array<std::optional<queue::BulkSummary>, 2> summaries{queue::BulkSummary::empty(priority),
                                                               queue::BulkSummary::empty(priority)};
    for (size_t run = 0; run < runs.size(); ++run) {
        const std::span<const queue::ItemTag> tags = runs[run];
        const size_t base = run % 2 == 0 ? 0 : runs[run - 1].size();
        std::optional<queue::BulkSummary>& summary = summaries[run / 2];
        for (size_t offset = 0; offset < tags.size(); ++offset) {
            const queue::ItemTag tag = tags[offset];
            const queue::ItemTag::Raw raw = tag.raw();
            if (raw.priority > priority || !raw.has_owner) {
                continue;
            }
            if (summary.has_value() && !summary->add(base + offset, tag)) {
                summary.reset();
            }
            if (raw.owner == run_owner && run_count != 0) {
                const size_t cost = static_cast<size_t>(raw.cost);
                run_bytes = run_bytes > SIZE_MAX - cost ? SIZE_MAX : run_bytes + cost;
                run_count += 1;
                continue;
            }
            if (run_count != 0) {
                loads.record_run(run_owner, run_bytes, run_count);
            }
            run_owner = raw.owner;
            run_bytes = static_cast<size_t>(raw.cost);
            run_count = 1;
        }
    }
    if (run_count != 0) {
        loads.record_run(run_owner, run_bytes, run_count);
    }
    return summaries;
}

void BulkVictimScan::better(std::optional<std::pair<size_t, uint8_t>>& slot, size_t index, uint8_t priority) {
    // Items arrive in queue order: only a strictly lower priority wins.
    if (!slot.has_value() || priority < slot->second) {
        slot = std::make_pair(index, priority);
    }
}

void BulkVictimScan::note(size_t queue, std::optional<uint32_t> stream, uint8_t priority, size_t index) {
    better(any[queue], index, priority);
    if (count == 0) {
        first_stream = stream;
        one_stream = true;
    } else if (one_stream && first_stream != std::optional<std::optional<uint32_t>>(stream)) {
        one_stream = false;
    }
    count += 1;
}

std::optional<std::array<std::optional<std::pair<size_t, uint8_t>>, 2>> BulkVictimScan::positions(
    std::optional<uint32_t> stream) const {
    if (!stream.has_value()) {
        return any;
    }
    if (one_stream && first_stream.has_value() && *first_stream == stream) {
        return any;
    }
    return std::nullopt;
}

#endif

std::span<const RouterSideId> PlannedSides::as_slice() const {
    if (const auto* one = std::get_if<0>(&v)) {
        if (one->has_value()) {
            return std::span<const RouterSideId>(&**one, 1);
        }
        return {};
    }
    return std::span<const RouterSideId>(std::get<1>(v));
}

}  // namespace sedsnet::router
