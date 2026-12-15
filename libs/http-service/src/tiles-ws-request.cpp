#include "tiles-ws-request.h"

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

namespace mapget::detail
{

/** Read a numeric JSON field as non-negative int64, clamping unsigned overflow. */
int64_t parseNonNegativeInt64(const nlohmann::json& j, std::string_view key)
{
    const auto keyString = std::string(key);
    const auto it = j.find(keyString);
    if (it == j.end()) {
        return 0;
    }
    if (it->is_number_unsigned()) {
        const auto raw = it->get<uint64_t>();
        const auto max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        return static_cast<int64_t>(std::min(raw, max));
    }
    if (it->is_number_integer()) {
        const auto raw = it->get<int64_t>();
        return std::max<int64_t>(0, raw);
    }
    return 0;
}

/** Build the canonical key used for matching client tile requests to backend frames. */
MapPartitionKey
makeCanonicalRequestedTileKey(std::string_view mapId, std::string_view layerId, PartitionId tileId)
{
    return MapPartitionKey(
        REQUEST_TILE_LAYER_TYPE,
        std::string(mapId),
        std::string(layerId),
        tileId);
}

/** Normalize an existing backend tile key into the request-key namespace. */
MapPartitionKey makeCanonicalRequestedTileKey(MapPartitionKey key)
{
    key.layer_ = REQUEST_TILE_LAYER_TYPE;
    return key;
}

std::string filterSubscriptionKey(
    std::string_view filterId,
    uint64_t generation)
{
    return std::string(filterId) + ":" +
        std::to_string(generation);
}

std::string filterRequestKey(
    std::string_view filterId,
    uint64_t generation)
{
    return filterSubscriptionKey(filterId, generation);
}

/** Decorate a canonical tile key so concurrent subsets do not collide. */
MapPartitionKey makeFilterRequestedTileKey(MapPartitionKey key, std::string_view filterKey)
{
    key = makeCanonicalRequestedTileKey(std::move(key));
    key.layerId_.append("#filter:");
    key.layerId_.append(filterKey);
    return key;
}

/** Build either a normal tile key or filter-specific key for the same source tile. */
MapPartitionKey makeRequestedTileKey(MapPartitionKey key, std::optional<std::string_view> filterKey)
{
    if (filterKey && !filterKey->empty()) {
        return makeFilterRequestedTileKey(std::move(key), *filterKey);
    }
    return makeCanonicalRequestedTileKey(std::move(key));
}

/** Extract the subscription identity carried by a subset layer. */
std::optional<std::string> filterRequestKey(PartitionLayer::Ptr const& layer)
{
    auto subset = std::dynamic_pointer_cast<PartitionSubsetLayer>(layer);
    if (!subset) {
        return std::nullopt;
    }
    return filterRequestKey(
        subset->filterId(),
        subset->generation());
}

} // namespace mapget::detail
