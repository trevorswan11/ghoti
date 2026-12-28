#include "gir/function.hh"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <stdx/assert.hh>
#include <stdx/types.hh>

#include "gir/instruction.hh"
#include "gir/segment.hh"
#include "types/type.hh"

namespace ghoti::gir {

auto function::add_param(std::string name, types::type& param_type) -> parameter& {
    const auto param_id{local_id::make_param(params_.size())};
    return *params_.emplace_back(arena_.make<parameter>(std::move(name), param_type, param_id));
}

auto function::add_segment() -> segment& {
    const auto new_id{static_cast<segment_id>(segments_.size())};
    return *segments_.emplace_back(arena_.make<segment>(arena_, new_id));
}

auto function::split_segment(segment_id id, usize at) -> segment_id {
    auto& rest{add_segment()};
    auto& from{get_segment(id)->get_instructions()};
    ASSERT(at <= from.size(), "a segment is split among its instructions");
    const auto cut{from.begin() + static_cast<idiff>(at)};
    rest.get_instructions().assign(cut, from.end());
    from.erase(cut, from.end());

    for (auto& constant : constant_variables_) {
        if (constant.segment != id || constant.after < at) { continue; }
        constant.segment = rest.get_id();
        constant.after -= at;
    }
    return rest.get_id();
}

auto function::clear_unreachable() -> void {
    const auto reachable{reachable_segments()};
    for (usize i{0}; i < segments_.size(); ++i) {
        if (reachable[i]) { continue; }
        segments_[i]->get_instructions().clear();
        segments_[i]->append({.kind = instruction_kind::UNREACHABLE});
    }
}

auto function::reachable_segments() const -> std::vector<bool> {
    const auto&       segments{get_segments()};
    std::vector<bool> reachable(segments.size(), false);
    if (segments.empty()) { return reachable; }

    std::vector<segment_id> worklist{segments[0]->get_id()};
    reachable[0] = true;
    while (!worklist.empty()) {
        const auto current{get_segment_opt(worklist.back())};
        worklist.pop_back();
        if (!current) { continue; }
        for (const auto inst : current->get_instructions()) {
            for (const auto successor :
                 {inst->target_segment, inst->true_segment, inst->false_segment}) {
                if (!successor) { continue; }
                const auto target{std::to_underlying(*successor)};
                if (target < segments.size() && !reachable[target]) {
                    reachable[target] = true;
                    worklist.emplace_back(*successor);
                }
            }
        }
    }
    return reachable;
}

auto function::ordered_segments() const -> std::vector<segment_id> {
    std::vector<segment_id> order;
    if (segments_.empty()) { return order; }

    // Each segment is followed by those it branches to, the first of them nearest
    std::vector<bool>                        seen(segments_.size(), false);
    std::vector<std::pair<segment_id, bool>> worklist{{segments_.front()->get_id(), false}};
    while (!worklist.empty()) {
        const auto [id, finished]{worklist.back()};
        worklist.pop_back();
        if (finished) {
            order.emplace_back(id);
            continue;
        }
        const auto at{std::to_underlying(id)};
        if (at >= segments_.size() || seen[at]) { continue; }
        seen[at] = true;
        worklist.emplace_back(id, true);
        for (const auto inst : segments_[at]->get_instructions()) {
            for (const auto successor :
                 {inst->target_segment, inst->true_segment, inst->false_segment}) {
                if (successor) { worklist.emplace_back(*successor, false); }
            }
        }
    }
    std::ranges::reverse(order);
    return order;
}

} // namespace ghoti::gir
