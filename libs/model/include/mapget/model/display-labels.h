#pragma once

#include <cstddef>
#include <map>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace mapget
{
struct DataSourceInfo;

/** Trim surrounding ASCII whitespace; an empty producer caption is absent. */
[[nodiscard]] std::optional<std::string> normalizedDisplayLabel(std::string_view text);

/** Literal captions configured on one source descriptor. The catalog publishes resolved text. */
class DataSourceLabels
{
public:
    static constexpr std::size_t MaxTextBytes = 4096;
    static constexpr std::size_t MaxLayerLabels = 512;

    /** Read mapLabel and the exact layer-labels dictionary from a source entry. */
    [[nodiscard]] static DataSourceLabels fromJson(nlohmann::json const& descriptor);
    /** Apply on detached metadata at publication, including newly composed layers. */
    void apply(DataSourceInfo& info) const;

private:
    std::optional<std::string> map_;
    std::map<std::string, std::string, std::less<>> layers_;
};
}
