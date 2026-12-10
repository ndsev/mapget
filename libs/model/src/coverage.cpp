#include "coverage.h"
#include "mapget/log.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <tuple>

namespace mapget
{
namespace
{
/** Validate geographic metadata before trusting any negative membership result. */
bool validBounds(CoverageBounds const& b)
{
    return std::isfinite(b.west_) && std::isfinite(b.south_) && std::isfinite(b.east_) &&
        std::isfinite(b.north_) && b.west_ >= -180 && b.west_ <= 180 &&
        b.east_ >= -180 && b.east_ <= 180 && b.south_ >= -90 && b.north_ <= 90 &&
        b.south_ <= b.north_;
}

/** Split a packed-grid interval at its geographic wrap seam. */
std::vector<std::pair<uint32_t, uint32_t>> splitInterval(uint32_t first, uint32_t last, uint32_t seam)
{
    if (seam && first < seam && last >= seam) return {{first, seam - 1}, {seam, last}};
    return {{first, last}};
}

/** Project a compact packed rectangle without confusing Greenwich with the dateline. */
void appendGridRectangle(std::vector<CoverageBounds>& output, uint32_t x0, uint32_t y0,
    uint32_t x1, uint32_t y1, int level)
{
    for (auto [left, right] : splitInterval(x0, x1, uint32_t{1} << level)) {
        for (auto [bottom, top] : splitInterval(y0, y1, level ? uint32_t{1} << (level - 1) : 0)) {
            auto a = CoverageQuery::tileBounds(TileId::fromTileXY(left, bottom, level));
            auto b = CoverageQuery::tileBounds(TileId::fromTileXY(right, top, level));
            output.push_back({a.west_, a.south_, b.east_, b.north_});
        }
    }
}

/** Move every ring into its enclosing box's longitude interval. */
ndsmath::PlanarRing unwrapRing(std::vector<std::array<double, 2>> const& input, CoverageBounds b)
{
    ndsmath::PlanarRing result;
    result.reserve(input.size());
    for (auto const& p : input) {
        if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || p[0] < -180 || p[0] > 180 ||
            p[1] < b.south_ || p[1] > b.north_)
            throw std::invalid_argument("Spatial extent ring contains an invalid position.");
        auto x = p[0] < b.west_ ? p[0] + 360 : p[0];
        if (x < b.west_ || x > b.east_)
            throw std::invalid_argument("Spatial extent ring lies outside its bounding box.");
        result.emplace_back(x, p[1]);
    }
    return result;
}
}

CoverageBounds CoverageTileRange::bounds() const
{
    auto size = std::ldexp(180.0, -level_);
    return {-180 + minX_ * size, -90 + minY_ * size,
        -180 + (maxX_ + 1) * size, -90 + (maxY_ + 1) * size};
}

TileId CoverageTileRange::tile() const
{
    auto b = bounds();
    return TileId::fromWgs84((b.west_ + b.east_) * .5, (b.south_ + b.north_) * .5, level_);
}

CoverageBounds CoverageQuery::tileBounds(TileId tile)
{
    auto sw = tile.southWestWgs84(), ne = tile.northEastWgs84();
    // At level zero the single packed Y cell wraps the entire latitude domain.
    return {sw.first, tile.level() ? sw.second : -90,
        ne.first, tile.level() ? ne.second : 90};
}

namespace detail
{
struct PreparedCoverage
{
    using Relation = CoverageQuery::Relation;
    struct Region
    {
        std::vector<CoverageBounds> rectangles_;
        ndsmath::PlanarRing exterior_;
        std::vector<ndsmath::PlanarRing> holes_;
        bool geographic_ = false;
        std::optional<int> dataLevel_;
    };
    struct Item
    {
        size_t region_, rectangle_;
    };
    struct Node
    {
        CoverageBounds bounds_;
        size_t first_, end_, right_ = 0;
    };
    // Index occupied bounds, not all cells at the requested display resolution.
    struct Index
    {
        std::vector<Item> items_;
        std::vector<Node> nodes_;
    };
    std::vector<Region> regions_;
    std::map<int, Index> indices_;  // -1 is the unscoped geometry
    size_t retainedBytes_ = 0;
    bool valid_ = true;
    bool complete_ = false;
    bool hasBounds_ = false;
    struct LevelState
    {
        bool valid;
        bool complete;
    };
    std::optional<std::map<int, LevelState>> completeByLevel_;
    mutable std::once_flag overlapOnce_;
    mutable std::optional<std::pair<size_t, size_t>> overlap_;

    PreparedCoverage(CoverageGeometry const& raw, std::string_view layerId);
    bool appendGrid(std::vector<Coverage> const& grid, std::optional<int> level);
    void index();
    void build(Index& index, size_t first, size_t end);
    [[nodiscard]] CoverageBounds const& box(Item item) const
    {
        return regions_[item.region_].rectangles_[item.rectangle_];
    }
    [[nodiscard]] size_t bytes() const;
    [[nodiscard]] std::optional<std::pair<size_t, size_t>> findOverlap() const;
    template <class Visitor>
    void visit(
        CoverageBounds area,
        std::optional<int> level,
        std::optional<size_t> selected,
        Visitor visitor) const;
};
}  // namespace detail

CoverageGeometry const& LayerInfo::coverageGeometry() const
{
    return coverageDomain_ ? static_cast<CoverageGeometry const&>(*coverageDomain_) : *this;
}

CoverageQuery::CoverageQuery(LayerInfo const& layer)
    : hintsOnly_(
          layer.serviceMetadata_ || (layer.coverageDomain_ && layer.coverageComplete_ == false))
{
    if (auto const& domain = layer.coverageDomain_) {
        std::call_once(
            domain->prepareOnce_,
            [&]
            {
                domain->prepared_ =
                    std::make_shared<detail::PreparedCoverage>(*domain, layer.layerId_);
                domain->preparedBytes_
                    .store(domain->prepared_->retainedBytes_, std::memory_order_relaxed);
            });
        geometry_ = domain->prepared_;
    }
    else
        geometry_ = std::make_shared<detail::PreparedCoverage>(layer, layer.layerId_);
}

detail::PreparedCoverage::PreparedCoverage(CoverageGeometry const& layer, std::string_view layerId)
{
    if (layer.coverageByLevel_) {
        completeByLevel_.emplace();
        complete_ = !layer.coverageByLevel_->empty();
        for (auto const& [level, domain] : *layer.coverageByLevel_) {
            if (level < 0 || level > 15) {
                valid_ = false;
                continue;
            }
            const bool valid = appendGrid(domain.coverage_, level);
            completeByLevel_->emplace(level, LevelState{valid, domain.complete_ && valid});
            valid_ &= valid;
            complete_ &= domain.complete_;
        }
        complete_ &= valid_;
        index();
        return;
    }
    if (layer.spatialExtent_) {
        for (auto const& extent : *layer.spatialExtent_) {
            Region region;
            region.geographic_ = true;
            try {
                auto const& v = extent.bounds_;
                CoverageBounds b{v[0], v[1], v[2], v[3]};
                if (!validBounds(b)) throw std::invalid_argument("Invalid spatial extent bounds.");
                if (b.east_ < b.west_) b.east_ += 360;
                if (extent.exterior_) {
                    region.exterior_ = unwrapRing(*extent.exterior_, b);
                    for (auto const& hole : extent.holes_)
                        region.holes_.push_back(unwrapRing(hole, b));
                    if (!ndsmath::validPolygonArea(region.exterior_, region.holes_))
                        throw std::invalid_argument("Invalid spatial extent polygon or holes.");
                    b = {region.exterior_.front().x, region.exterior_.front().y,
                        region.exterior_.front().x, region.exterior_.front().y};
                    for (auto p : region.exterior_) {
                        b.west_ = std::min(b.west_, p.x); b.east_ = std::max(b.east_, p.x);
                        b.south_ = std::min(b.south_, p.y); b.north_ = std::max(b.north_, p.y);
                    }
                }
                else if (!extent.holes_.empty())
                    throw std::invalid_argument("Spatial extent holes require an exterior.");
                region.rectangles_.push_back(b);
            }
            catch (std::exception const& error) {
                valid_ = false;
                region = {};
                log().warn("Incomplete spatial coverage for {}: {}", layerId, error.what());
            }
            regions_.push_back(std::move(region));
        }
    }
    else
        valid_ = appendGrid(layer.coverage_, {});
    complete_ = valid_ && layer.coverageComplete_.value_or(false);
    index();
}

bool detail::PreparedCoverage::appendGrid(
    std::vector<Coverage> const& grid,
    std::optional<int> level)
{
    bool valid = true;
    for (auto const& coverage : grid) {
        Region region;
        region.dataLevel_ = level;
        auto const a = coverage.min_, b = coverage.max_;
        if (!a.isValid() || !b.isValid() || a.level() != b.level() || a.x() > b.x() ||
            a.y() > b.y())
        {
            valid = false;
            regions_.push_back(std::move(region));
            continue;
        }
        auto width = uint64_t{b.x()} - a.x() + 1, height = uint64_t{b.y()} - a.y() + 1;
        if (!coverage.filled_.empty() && coverage.filled_.size() != width * height) {
            valid = false;
            regions_.push_back(std::move(region));
            continue;
        }
        if (coverage.filled_.empty())
            appendGridRectangle(region.rectangles_, a.x(), a.y(), b.x(), b.y(), a.level());
        else {
            // Cost is proportional to the supplied mask, never to its fine-level descendants.
            std::map<std::pair<uint32_t, uint32_t>, std::pair<uint32_t, uint32_t>> active;
            for (uint32_t y = a.y(); y <= b.y() + 1; ++y) {
                std::set<std::pair<uint32_t, uint32_t>> row;
                if (y <= b.y()) {
                    for (uint32_t x = a.x(); x <= b.x();) {
                        if (!coverage.filled_[(y - a.y()) * width + x - a.x()]) {
                            ++x;
                            continue;
                        }
                        auto first = x++;
                        while (x <= b.x() && coverage.filled_[(y - a.y()) * width + x - a.x()])
                            ++x;
                        row.emplace(first, x - 1);
                    }
                }
                for (auto it = active.begin(); it != active.end();) {
                    if (row.contains(it->first)) {
                        ++it;
                        continue;
                    }
                    appendGridRectangle(
                        region.rectangles_,
                        it->first.first,
                        it->second.first,
                        it->first.second,
                        it->second.second,
                        a.level());
                    it = active.erase(it);
                }
                for (auto run : row) {
                    auto [it, inserted] = active.try_emplace(run, y, y);
                    if (!inserted)
                        it->second.second = y;
                }
            }
        }
        regions_.push_back(std::move(region));
    }
    return valid;
}

namespace
{
bool disjoint(CoverageBounds a, CoverageBounds b, bool closed)
{
    return closed ?
        a.east_ < b.west_ || a.west_ > b.east_ || a.north_ < b.south_ || a.south_ > b.north_ :
        a.east_ <= b.west_ || a.west_ >= b.east_ || a.north_ <= b.south_ || a.south_ >= b.north_;
}

CoverageBounds envelope(CoverageBounds a, CoverageBounds b)
{
    return {
        std::min(a.west_, b.west_),
        std::min(a.south_, b.south_),
        std::max(a.east_, b.east_),
        std::max(a.north_, b.north_)};
}
}  // namespace

void detail::PreparedCoverage::index()
{
    for (size_t r = 0; r < regions_.size(); ++r) {
        auto const& region = regions_[r];
        if (region.rectangles_.empty())
            continue;
        auto& items = indices_[region.dataLevel_.value_or(-1)].items_;
        for (size_t i = 0; i < region.rectangles_.size(); ++i)
            items.push_back({r, i});
    }
    for (auto& [level, tree] : indices_)
        build(tree, 0, tree.items_.size());
    hasBounds_ = !indices_.empty();
    retainedBytes_ = bytes();
}

void detail::PreparedCoverage::build(Index& tree, size_t first, size_t end)
{
    auto bounds = box(tree.items_[first]);
    for (auto i = first + 1; i < end; ++i)
        bounds = envelope(bounds, box(tree.items_[i]));
    const auto node = tree.nodes_.size();
    tree.nodes_.push_back({bounds, first, end});
    if (end - first <= 8)
        return;
    auto middle = first + (end - first) / 2;
    bool splitX = bounds.east_ - bounds.west_ >= bounds.north_ - bounds.south_;
    auto center = [&, splitX](Item item)
    {
        auto const& b = box(item);
        return splitX ? b.west_ + b.east_ : b.south_ + b.north_;
    };
    std::nth_element(
        tree.items_.begin() + first,
        tree.items_.begin() + middle,
        tree.items_.begin() + end,
        [&](Item a, Item b) { return center(a) < center(b); });
    build(tree, first, middle);
    tree.nodes_[node].right_ = tree.nodes_.size();
    build(tree, middle, end);
}

template <class Visitor>
void detail::PreparedCoverage::visit(
    CoverageBounds area,
    std::optional<int> level,
    std::optional<size_t> selected,
    Visitor visitor) const
{
    auto search = [&](Index const& tree)
    {
        for (double shift : {0., -360., 360.}) {
            auto a = area;
            a.west_ += shift;
            a.east_ += shift;
            auto descend = [&](auto const& self, size_t node) -> bool
            {
                auto const& n = tree.nodes_[node];
                if (disjoint(a, n.bounds_, true))
                    return true;
                if (n.right_)
                    return self(self, node + 1) && self(self, n.right_);
                for (auto i = n.first_; i < n.end_; ++i) {
                    const auto item = tree.items_[i];
                    if (selected && *selected != item.region_)
                        continue;
                    auto const& region = regions_[item.region_];
                    auto const& b = box(item);
                    if (disjoint(a, b, region.geographic_))
                        continue;
                    auto hit = Relation::Boundary;
                    if (!region.exterior_.empty())
                        hit = ndsmath::classifyPolygonRectangle(
                            region.exterior_,
                            region.holes_,
                            {a.west_, a.south_},
                            {a.east_, a.north_});
                    else if (
                        a.west_ >= b.west_ && a.east_ <= b.east_ && a.south_ >= b.south_ &&
                        a.north_ <= b.north_)
                        hit = Relation::Inside;
                    if (hit != Relation::Outside && !visitor(item.region_, hit))
                        return false;
                }
                return true;
            };
            if (!descend(descend, 0))
                return false;
        }
        return true;
    };
    if (level) {
        if (auto i = indices_.find(-1); i != indices_.end() && !search(i->second))
            return;
        if (*level >= 0)
            if (auto i = indices_.find(*level); i != indices_.end())
                search(i->second);
    }
    else
        for (auto const& [key, tree] : indices_)
            if (!search(tree))
                return;
}

size_t detail::PreparedCoverage::bytes() const
{
    size_t bytes = sizeof(*this) + regions_.capacity() * sizeof(Region);
    for (auto const& region : regions_) {
        bytes += region.rectangles_.capacity() * sizeof(CoverageBounds) +
            region.exterior_.capacity() * sizeof(ndsmath::PlanarRing::value_type) +
            region.holes_.capacity() * sizeof(ndsmath::PlanarRing);
        for (auto const& hole : region.holes_)
            bytes += hole.capacity() * sizeof(ndsmath::PlanarRing::value_type);
    }
    for (auto const& [level, tree] : indices_)
        bytes += sizeof(Index) + 4 * sizeof(void*) + tree.items_.capacity() * sizeof(Item) +
            tree.nodes_.capacity() * sizeof(Node);
    if (completeByLevel_)
        bytes += completeByLevel_->size() *
            (sizeof(std::pair<const int, LevelState>) + 3 * sizeof(void*));
    return bytes;
}

size_t CoverageQuery::retainedMemoryBytes() const
{
    return geometry_->retainedBytes_;
}

size_t CoverageDomain::preparedMemoryBytes() const
{
    return preparedBytes_.load(std::memory_order_relaxed);
}

bool CoverageQuery::valid(std::optional<int> level) const
{
    if (level && geometry_->completeByLevel_) {
        auto i = geometry_->completeByLevel_->find(*level);
        return i == geometry_->completeByLevel_->end() || i->second.valid;
    }
    return geometry_->valid_;
}
bool CoverageQuery::hasBounds() const
{
    return geometry_->hasBounds_;
}
size_t CoverageQuery::regionCount() const
{
    return geometry_->regions_.size();
}

bool CoverageQuery::complete(std::optional<int> level) const
{
    if (hintsOnly_)
        return false;
    if (level && geometry_->completeByLevel_) {
        auto entry = geometry_->completeByLevel_->find(*level);
        return entry != geometry_->completeByLevel_->end() && entry->second.complete;
    }
    return geometry_->complete_;
}

CoverageQuery::Relation CoverageQuery::classify(CoverageBounds area, std::optional<size_t> selected,
    std::optional<int> level) const
{
    if (area.east_ < area.west_)
        area.east_ += 360.;
    auto result = Relation::Outside;
    geometry_->visit(
        area,
        level,
        selected,
        [&](size_t, Relation hit)
        {
            result = hit;
            return hit != Relation::Inside;
        });
    return result;
}

std::optional<std::pair<size_t, size_t>> CoverageQuery::overlappingPolygons() const
{
    std::call_once(
        geometry_->overlapOnce_,
        [&] { geometry_->overlap_ = geometry_->findOverlap(); });
    return geometry_->overlap_;
}

std::optional<std::pair<size_t, size_t>> detail::PreparedCoverage::findOverlap() const
{
    if (!valid_) return {};
    for (size_t i = 0; i < regions_.size(); ++i) {
        auto const& a = regions_[i];
        if (a.exterior_.empty()) continue;
        auto const& ab = a.rectangles_.front();
        for (size_t j = i + 1; j < regions_.size(); ++j) {
            auto const& b = regions_[j];
            if (b.exterior_.empty()) continue;
            auto const& bb = b.rectangles_.front();
            if (ab.north_ < bb.south_ || bb.north_ < ab.south_) continue;
            for (auto shift : {-360., 0., 360.}) {
                if (ab.east_ < bb.west_ + shift || bb.east_ + shift < ab.west_) continue;
                auto exterior = b.exterior_;
                auto holes = b.holes_;
                for (auto& p : exterior) p.x += shift;
                for (auto& hole : holes) for (auto& p : hole) p.x += shift;
                if (ndsmath::polygonAreasIntersect(a.exterior_, a.holes_, exterior, holes))
                    return std::pair{i, j};
            }
        }
    }
    return {};
}

bool CoverageQuery::permits(TileId tile) const
{
    return !tile.isValid() || !complete(tile.level()) ||
        classify(tileBounds(tile), {}, tile.level()) != Relation::Outside;
}

std::optional<size_t> CoverageQuery::regionForTile(TileId tile) const
{
    if (!tile.isValid()) return {};
    std::optional<size_t> first;
    geometry_->visit(
        tileBounds(tile),
        tile.level(),
        {},
        [&](size_t region, Relation)
        {
            if (!first || region < *first)
                first = region;
            return *first != 0;
        });
    return first;
}

std::vector<CoverageBounds> CoverageQuery::bounds(std::optional<size_t> selected, std::optional<int> displayLevel) const
{
    auto const& regions_ = geometry_->regions_;
    std::vector<CoverageBounds> result;
    if (displayLevel && (*displayLevel < 0 || *displayLevel > 15)) return result;
    auto begin = selected.value_or(0), end = selected ? begin + 1 : regions_.size();
    for (auto i = begin; i < std::min(end, regions_.size()); ++i) {
        if (displayLevel && regions_[i].dataLevel_ && regions_[i].dataLevel_ != displayLevel) continue;
        for (auto area : regions_[i].rectangles_) {
            if (!displayLevel) { result.push_back(area); continue; }
            // Geographic boundaries are closed. Include both incident cells;
            // grid masks already describe half-open cell areas.
            if (regions_[i].geographic_) {
                const double epsilon = std::ldexp(180., -*displayLevel) * 1e-9;
                area.west_ -= epsilon; area.east_ += epsilon;
                area.south_ -= epsilon; area.north_ += epsilon;
            }
            for (auto const& range : viewportRanges(area, *displayLevel)) result.push_back(range.bounds());
        }
    }
    return result;
}

std::vector<CoverageTileRange> CoverageQuery::viewportRanges(CoverageBounds b, int level)
{
    if (level < 0 || level > 15 || !std::isfinite(b.west_) || !std::isfinite(b.east_) ||
        !std::isfinite(b.south_) || !std::isfinite(b.north_) || b.north_ <= b.south_) return {};
    if (b.east_ < b.west_) b.east_ += 360;
    auto width = std::min(360., b.east_ - b.west_);
    if (width <= 0 || b.north_ <= -90 || b.south_ >= 90) return {};
    b.west_ = std::fmod(std::fmod(b.west_ + 180., 360.) + 360., 360.) - 180.;
    b.east_ = b.west_ + width;
    auto size = std::ldexp(180., -level);
    auto nx = uint32_t{1} << (level + 1), ny = uint32_t{1} << level;
    auto lower = [&](double value, double origin, uint32_t count) {
        return static_cast<uint32_t>(std::clamp(std::floor((value - origin) / size), 0., double(count - 1)));
    };
    auto upper = [&](double value, double origin, uint32_t count) {
        return static_cast<uint32_t>(std::clamp(std::ceil((value - origin) / size) - 1, 0., double(count - 1)));
    };
    auto y0 = lower(b.south_, -90, ny), y1 = upper(b.north_, -90, ny);
    if (width >= 360) return {{0, y0, nx - 1, y1, level}};
    std::vector<CoverageTileRange> result{{lower(b.west_, -180, nx), y0,
        upper(std::min(180., b.east_), -180, nx), y1, level}};
    if (b.east_ > 180) result.push_back({0, y0, upper(b.east_ - 360, -180, nx), y1, level});
    // A wrapped viewport can touch the same coarse cell from both ends.
    if (result.size() == 2 && result[1].maxX_ >= result[0].minX_)
        return {{0, y0, nx - 1, y1, level}};
    return result;
}

std::pair<CoverageTileRange, CoverageTileRange> CoverageQuery::split(CoverageTileRange a)
{
    auto b = a;
    if (a.maxX_ - a.minX_ >= a.maxY_ - a.minY_ && a.minX_ < a.maxX_) {
        a.maxX_ = a.minX_ + (a.maxX_ - a.minX_) / 2;
        b.minX_ = a.maxX_ + 1;
    }
    else {
        a.maxY_ = a.minY_ + (a.maxY_ - a.minY_) / 2;
        b.minY_ = a.maxY_ + 1;
    }
    return {a, b};
}

std::vector<CoverageTileRange> CoverageQuery::rectangles(CoverageBounds viewport, int level) const
{
    auto pending = viewportRanges(viewport, level);
    std::vector<CoverageTileRange> result;
    while (!pending.empty()) {
        auto range = pending.back(); pending.pop_back();
        auto relation = classify(range.bounds(), {}, level);
        if (relation == Relation::Outside) continue;
        if (relation == Relation::Inside || (range.minX_ == range.maxX_ && range.minY_ == range.maxY_))
            result.push_back(range);
        else {
            auto [a, b] = split(range);
            pending.push_back(b); pending.push_back(a);
        }
    }
    return result;
}
}
