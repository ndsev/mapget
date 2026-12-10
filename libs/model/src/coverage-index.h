#pragma once

#include <algorithm>
#include <vector>
#include "mapget/model/coverage.h"

namespace mapget::detail
{
/** Bounding-volume hierarchy over the occupied rectangles of one data level.
 * Leaves keep the original region/rectangle address, independent of spatial sort order.
 */
class CoverageBoundsIndex
{
public:
    struct Item
    {
        size_t region_, rectangle_;
    };

    void add(Item item) { items_.push_back(item); }

    /** Partition the occupied items; storage depends on source geometry, not zoom resolution. */
    template <class BoundsOf>
    void prepare(BoundsOf boundsOf)
    {
        nodes_.clear();
        if (!items_.empty())
            partition(0, items_.size(), boundsOf);
    }

    /** Call candidate for each item in overlapping leaves. Returning false ends the search.
     * Node envelopes include their boundary; exact geometry applies its own edge semantics.
     */
    template <class Candidate>
    bool visit(CoverageBounds area, Candidate candidate) const
    {
        auto descend = [&](auto const& self, size_t index) -> bool
        {
            auto const& node = nodes_[index];
            auto const& b = node.bounds_;
            if (area.east_ < b.west_ || area.west_ > b.east_ || area.north_ < b.south_ ||
                area.south_ > b.north_)
                return true;
            if (node.right_)
                return self(self, index + 1) && self(self, node.right_);
            for (auto i = node.first_; i != node.end_; ++i)
                if (!candidate(items_[i]))
                    return false;
            return true;
        };
        return nodes_.empty() || descend(descend, 0);
    }

    [[nodiscard]] size_t capacityBytes() const
    {
        return items_.capacity() * sizeof(Item) + nodes_.capacity() * sizeof(Node);
    }

private:
    struct Node
    {
        CoverageBounds bounds_;
        size_t first_, end_, right_ = 0;
    };

    template <class BoundsOf>
    void partition(size_t first, size_t end, BoundsOf const& boundsOf)
    {
        auto bounds = boundsOf(items_[first]);
        for (auto i = first + 1; i < end; ++i) {
            auto const& b = boundsOf(items_[i]);
            bounds.west_ = std::min(bounds.west_, b.west_);
            bounds.south_ = std::min(bounds.south_, b.south_);
            bounds.east_ = std::max(bounds.east_, b.east_);
            bounds.north_ = std::max(bounds.north_, b.north_);
        }
        auto const node = nodes_.size();
        nodes_.push_back({bounds, first, end});
        if (end - first <= 8)
            return;
        auto const middle = first + (end - first) / 2;
        bool const splitX = bounds.east_ - bounds.west_ >= bounds.north_ - bounds.south_;
        auto center = [&](Item item)
        {
            auto const& b = boundsOf(item);
            return splitX ? b.west_ + b.east_ : b.south_ + b.north_;
        };
        std::nth_element(
            items_.begin() + first,
            items_.begin() + middle,
            items_.begin() + end,
            [&](Item a, Item b) { return center(a) < center(b); });
        partition(first, middle, boundsOf);
        nodes_[node].right_ = nodes_.size();
        partition(middle, end, boundsOf);
    }

    std::vector<Item> items_;
    std::vector<Node> nodes_;
};
}  // namespace mapget::detail
