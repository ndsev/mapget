#include "mapget/model/display-labels.h"
#include "mapget/model/info.h"

#include <stdexcept>

namespace mapget
{
std::optional<std::string> normalizedDisplayLabel(std::string_view text)
{
    constexpr auto whitespace = " \t\r\n\f\v";
    auto first = text.find_first_not_of(whitespace);
    if (first == text.npos)
        return {};
    return std::string(text.substr(first, text.find_last_not_of(whitespace) - first + 1));
}

DataSourceLabels DataSourceLabels::fromJson(nlohmann::json const& descriptor)
{
    if (descriptor.contains("labels"))
        throw std::invalid_argument("Use mapLabel or an exact layer-labels mapping on the source.");
    auto caption = [](nlohmann::json const& value)
    {
        if (!value.is_string())
            throw std::invalid_argument("A configured caption must be text.");
        auto const& text = value.get_ref<std::string const&>();
        auto trimmed = normalizedDisplayLabel(text);
        if (!trimmed || text.size() > MaxTextBytes)
            throw std::invalid_argument(
                "A configured caption must contain text and fit in 4096 UTF-8 bytes.");
        return *trimmed;
    };
    DataSourceLabels labels;
    if (auto map = descriptor.find("mapLabel"); map != descriptor.end())
        labels.map_ = caption(*map);
    if (auto layers = descriptor.find("layer-labels"); layers != descriptor.end()) {
        if (!layers->is_object() || layers->size() > MaxLayerLabels)
            throw std::invalid_argument(
                "layer-labels must map at most 512 exact layer IDs to captions.");
        for (auto const& [id, value] : layers->items()) {
            if (id.empty() || id.size() > MaxTextBytes)
                throw std::invalid_argument(
                    "A caption key must be a nonempty layer ID of at most 4096 bytes.");
            labels.layers_.emplace(id, caption(value));
        }
    }
    return labels;
}

void DataSourceLabels::apply(DataSourceInfo& info) const
{
    auto normalize = [](std::optional<std::string>& label)
    {
        if (label)
            label = normalizedDisplayLabel(*label);
    };
    if (map_)
        info.mapLabel_ = map_;
    else
        normalize(info.mapLabel_);
    for (auto const& [id, layer] : info.layers_) {
        auto label = layers_.find(id);
        if (label != layers_.end())
            layer->layerLabel_ = label->second;
        else
            normalize(layer->layerLabel_);
    }
}
}
