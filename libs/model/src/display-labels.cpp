#include "mapget/model/display-labels.h"
#include "mapget/model/info.h"

#include <algorithm>
#include <set>

namespace mapget
{
std::optional<std::string> normalizedDisplayLabel(nlohmann::json const& value)
{
    if (!value.is_string()) return {};
    auto label = value.get<std::string>();
    auto first = label.find_first_not_of(" \t\r\n\f\v");
    if (first == std::string::npos) return {};
    return label.substr(first, label.find_last_not_of(" \t\r\n\f\v") - first + 1);
}

tl::expected<DisplayLabelRules::Pattern, std::string>
DisplayLabelRules::Pattern::parse(std::string const& text)
{
    if (text.empty() || text.size() > MaxTextBytes)
        return tl::unexpected("Selectors must contain 1 to 4096 UTF-8 bytes.");
    Pattern result;
    for (size_t i = 0; i < text.size(); ++i) {
        auto c = static_cast<unsigned char>(text[i]);
        if (c == '\\') {
            if (++i == text.size() || (text[i] != '*' && text[i] != '\\'))
                return tl::unexpected("Escape only literal '*' or backslash in a label selector.");
            result.tokens.push_back(static_cast<unsigned char>(text[i]));
        }
        else if (c == '*') {
            result.exact = false;
            if (result.tokens.empty() || result.tokens.back() != -1) result.tokens.push_back(-1);
        }
        else result.tokens.push_back(c);
    }
    return result;
}

bool DisplayLabelRules::Pattern::matches(std::string_view id) const
{
    size_t token = 0, pos = 0, star = std::string::npos, retry = 0;
    while (pos < id.size()) {
        if (token < tokens.size() && tokens[token] == static_cast<unsigned char>(id[pos])) {
            ++token; ++pos;
        }
        else if (token < tokens.size() && tokens[token] == -1) {
            star = token++; retry = pos;
        }
        else if (star != std::string::npos) {
            token = star + 1; pos = ++retry;
        }
        else return false;
    }
    while (token < tokens.size() && tokens[token] == -1) ++token;
    return token == tokens.size();
}

bool DisplayLabelRules::Rule::matches(std::string_view mapId, std::optional<std::string_view> layerId) const
{
    return layer.has_value() == layerId.has_value() && (!map || map->matches(mapId)) &&
        (!layer || layer->matches(*layerId));
}

bool DisplayLabelRules::Rule::exact() const
{
    return (!map || map->exact) && (!layer || layer->exact);
}

tl::expected<DisplayLabelRules, std::string>
DisplayLabelRules::fromJson(nlohmann::json const& value, bool requireMapId)
{
    if (!value.is_array() || value.size() > MaxRules)
        return tl::unexpected("Labels must be an array of at most 512 rules.");
    DisplayLabelRules result;
    std::set<std::string> selectors;
    for (size_t index = 0; index < value.size(); ++index) {
        auto const& raw = value[index];
        auto fail = [&](std::string message) -> tl::expected<DisplayLabelRules, std::string> {
            return tl::unexpected("Label rule " + std::to_string(index + 1) + ": " + message);
        };
        if (!raw.is_object()) return fail("Expected an object.");
        for (auto const& [key, _] : raw.items())
            if (key != "mapId" && key != "layerId" && key != "mapLabel" && key != "layerLabel")
                return fail("Unknown field '" + key + "'.");
        bool layer = raw.contains("layerLabel");
        if (layer == raw.contains("mapLabel") || layer != raw.contains("layerId"))
            return fail("Supply either mapLabel, or layerId and layerLabel.");
        if (requireMapId && !raw.contains("mapId")) return fail("A map selector is required.");
        auto const& text = raw[layer ? "layerLabel" : "mapLabel"];
        auto label = normalizedDisplayLabel(text);
        if (!label || text.get_ref<std::string const&>().size() > MaxTextBytes)
            return fail("A nonempty label of at most 4096 UTF-8 bytes is required.");
        Rule rule;
        rule.label = std::move(*label);
        for (auto const* key : {"mapId", "layerId"}) {
            if (!raw.contains(key)) continue;
            if (!raw[key].is_string()) return fail(std::string(key) + " must be a string.");
            auto pattern = Pattern::parse(raw[key].get<std::string>());
            if (!pattern) return fail(pattern.error());
            (std::string_view(key) == "mapId" ? rule.map : rule.layer) = std::move(*pattern);
        }
        // Compare compiled selectors, including escaped literals and redundant stars.
        auto selector = nlohmann::json::array({
            rule.map ? nlohmann::json(rule.map->tokens) : nlohmann::json(nullptr),
            rule.layer ? nlohmann::json(rule.layer->tokens) : nlohmann::json(nullptr)}).dump();
        if (!selectors.insert(selector).second) return fail("Duplicate target selector.");
        result.rules_.push_back(std::move(rule));
    }
    return result;
}

std::optional<std::string>
DisplayLabelRules::resolve(std::string_view mapId, std::optional<std::string_view> layerId) const
{
    Rule const* winner = nullptr;
    for (auto const& rule : rules_)
        if (rule.matches(mapId, layerId) && (!winner || rule.exact() || !winner->exact()))
            winner = &rule;
    return winner ? std::optional(winner->label) : std::nullopt;
}

void DisplayLabelRules::apply(DataSourceInfo& info) const
{
    if (auto label = resolve(info.mapId_)) info.mapLabel_ = std::move(label);
    for (auto& [id, layer] : info.layers_)
        if (auto label = resolve(info.mapId_, id)) layer->layerLabel_ = std::move(label);
}

nlohmann::json DisplayLabelRules::evaluate(nlohmann::json const& targets) const
{
    if (!targets.is_array()) return {{"error", "Label targets must be an array."}};
    auto labels = nlohmann::json::array();
    std::vector<size_t> counts(rules_.size(), 0);
    for (auto const& target : targets) {
        if (!target.is_object() || !target.contains("mapId") || !target["mapId"].is_string() ||
            (target.contains("layerId") && !target["layerId"].is_string()))
            return {{"error", "Label targets require string identifiers."}};
        auto const& mapId = target["mapId"].get_ref<std::string const&>();
        auto layerId = target.contains("layerId")
            ? std::optional<std::string_view>(target["layerId"].get_ref<std::string const&>()) : std::nullopt;
        auto label = resolve(mapId, layerId);
        labels.push_back(label ? nlohmann::json(*label) : nlohmann::json(nullptr));
        for (size_t i = 0; i < rules_.size(); ++i)
            if (rules_[i].matches(mapId, layerId)) ++counts[i];
    }
    return {{"labels", labels}, {"matches", counts}};
}

std::string resolveDisplayLabels(std::string const& rules, std::string const& targets)
{
    auto parsed = DisplayLabelRules::fromJson(nlohmann::json::parse(rules, nullptr, false), true);
    if (!parsed) return nlohmann::json{{"error", parsed.error()}}.dump();
    return parsed->evaluate(nlohmann::json::parse(targets, nullptr, false)).dump();
}
}
