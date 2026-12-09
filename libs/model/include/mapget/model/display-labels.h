#pragma once

#include <nlohmann/json.hpp>
#include <tl/expected.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mapget
{
struct DataSourceInfo;

/** Trim optional presentation metadata without altering the underlying identifier. */
[[nodiscard]] std::optional<std::string> normalizedDisplayLabel(nlohmann::json const& value);

/** Bounded, literal-ID label rules shared by datasource configuration and browser preferences. */
class DisplayLabelRules
{
public:
    static constexpr size_t MaxRules = 512;
    static constexpr size_t MaxTextBytes = 4096;

    /** Validate and compile a rule list; browser overrides require an explicit map selector. */
    [[nodiscard]] static tl::expected<DisplayLabelRules, std::string>
    fromJson(nlohmann::json const& value, bool requireMapId = false);

    /** Resolve one target, preferring exact targets and then the last matching rule. */
    [[nodiscard]] std::optional<std::string>
    resolve(std::string_view mapId, std::optional<std::string_view> layerId = {}) const;

    /** Decorate an exclusively owned catalog snapshot; no identity or schema fields change. */
    void apply(DataSourceInfo& info) const;

    /** Evaluate browser targets together, returning effective overrides and per-rule match counts. */
    [[nodiscard]] nlohmann::json evaluate(nlohmann::json const& targets) const;

private:
    /** Compiled byte literals and wildcard tokens; '*' matches zero or more bytes, including '/'. */
    struct Pattern
    {
        std::vector<int> tokens;
        bool exact = true;
        /** Compile '*' and the two literal escapes, rejecting unfinished or unknown escapes. */
        static tl::expected<Pattern, std::string> parse(std::string const& text);
        /** Anchored glob match without a regular-expression engine or recursive backtracking. */
        bool matches(std::string_view id) const;
    };

    struct Rule
    {
        std::optional<Pattern> map;
        std::optional<Pattern> layer;
        std::string label;
        /** A map rule never matches a layer target, or vice versa. */
        bool matches(std::string_view mapId, std::optional<std::string_view> layerId) const;
        /** An omitted datasource-local map selector is exact within that source. */
        bool exact() const;
    };
    std::vector<Rule> rules_;
};

/** JSON bridge for the WASM consumer; invalid inputs return an error instead of throwing. */
[[nodiscard]] std::string resolveDisplayLabels(std::string const& rules, std::string const& targets);
}
