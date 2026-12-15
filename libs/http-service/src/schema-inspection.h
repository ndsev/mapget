#pragma once

#include <drogon/HttpRequest.h>
#include "mapget/model/mapschema.h"

namespace mapget::detail
{

/** One immutable artifact owns all selectors. Nothing here resolves a datasource or tile. */
struct SchemaInspection
{
    using Budget = std::function<void(size_t)>;
    std::string view;
    std::string layer;
    std::string feature;
    std::string attributeLayer;
    std::string attribute;
    std::string find;
    std::string codec;
    std::string identity;
    std::string after;
    std::string prefix;
    std::optional<size_t> series;
    std::optional<int64_t> rawCode;
    size_t offset = 0;
    simfil::TypeId root = 0;

    static SchemaInspection parse(drogon::HttpRequestPtr const& req, bool inventory);
    /** nullopt means an unknown binding, indistinguishable from an unavailable artifact. */
    std::optional<nlohmann::json> read(MapSchema const&, Budget const&) const;
    /** A separate result group; never inject declaration hits into the physical type finder. */
    nlohmann::json measurements(LayerSchema const&, Budget const&) const;
    /** Preserve integer metadata beyond JavaScript's safe range without a float round-trip. */
    static void protectInteger(nlohmann::json&);
};

}  // namespace mapget::detail
