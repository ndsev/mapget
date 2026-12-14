#include "featurelayer-filter.h"
#include "mapget/model/pointcloud-geometry.h"
#include "shapepoint.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <ranges>
#include <regex>
#include <set>
#include <tuple>
#include <typeinfo>
#include <unordered_map>
#include <utility>

#include "fmt/format.h"
#include "mapget/model/featureid.h"
#include "mapget/model/layerschema.h"
#include "mapget/model/mapschema.h"
#include "mapget/model/simfilexpressioncache.h"
#include "mapget/model/simfilutil.h"
#include "simfil/overlay.h"
#include "simfil/simfil.h"

namespace mapget
{
namespace
{

constexpr size_t CancellationCheckBatch = 1024;

/**
 * Amortize a borrowed cancellation callback across explicit traversal checkpoints.
 * The callback must outlive this probe. Checks do not interrupt an expression already evaluating.
 */
class CancellationProbe
{
public:
    explicit CancellationProbe(FeatureLayerFilterCancellationCheck const& check) : check_(check) {}

    [[nodiscard]] bool boundary() const { return check_ && check_(); }

    /** A model range can retain a copy without capturing this stack-owned scan. */
    [[nodiscard]] FeatureLayerFilterCancellationCheck const& callback() const { return check_; }

    [[nodiscard]] bool periodic()
    {
        ++iterations_;
        return iterations_ % CancellationCheckBatch == 0 && boundary();
    }

private:
    FeatureLayerFilterCancellationCheck const& check_;
    size_t iterations_ = 0;
};

class FeatureArrayView;

/** Request-local array storage whose feature pointers retain all referenced source pools. */
struct FeatureArrayViewStorage final : simfil::Model
{
    explicit FeatureArrayViewStorage(std::vector<model_ptr<Feature>> features)
        : features_(std::move(features))
    {
    }

    tl::expected<void, simfil::Error>
    resolve(simfil::ModelNode const& node, ResolveFn const& callback) const override;

    std::vector<model_ptr<Feature>> features_;
};

/** Transient SIMFIL array exposing owner-aware source Feature nodes directly. */
class FeatureArrayView final : public simfil::MandatoryDerivedModelNodeBase<FeatureArrayViewStorage>
{
public:
    explicit FeatureArrayView(std::vector<model_ptr<Feature>> features, simfil::detail::mp_key key)
        : simfil::MandatoryDerivedModelNodeBase<FeatureArrayViewStorage>(
              std::make_shared<FeatureArrayViewStorage>(std::move(features)),
              {simfil::ModelPool::Arrays, 0},
              key)
    {
    }

    explicit FeatureArrayView(simfil::ModelNode const& node, simfil::detail::mp_key key)
        : simfil::MandatoryDerivedModelNodeBase<FeatureArrayViewStorage>(node, key)
    {
    }

    [[nodiscard]] simfil::ValueType type() const override { return simfil::ValueType::Array; }

    [[nodiscard]] simfil::ModelNode::Ptr at(int64_t index) const override
    {
        if (index < 0 || static_cast<size_t>(index) >= model().features_.size()) {
            return {};
        }
        return simfil::ModelNode::Ptr(model().features_[static_cast<size_t>(index)]);
    }

    [[nodiscard]] uint32_t size() const override
    {
        return static_cast<uint32_t>(
            std::min<size_t>(model().features_.size(), std::numeric_limits<uint32_t>::max()));
    }

    bool iterate(IterCallback const& callback) const override
    {
        for (auto const& feature : model().features_) {
            if (!callback(*feature)) {
                return false;
            }
        }
        return true;
    }
};

tl::expected<void, simfil::Error>
FeatureArrayViewStorage::resolve(simfil::ModelNode const& node, ResolveFn const& callback) const
{
    auto resolved = simfil::model_ptr<FeatureArrayView>::make(node);
    callback(*resolved);
    return {};
}

/** Convert one transport binding into its SIMFIL scalar representation. */
simfil::Value bindingValue(FeatureLayerFilterBinding const& binding)
{
    return std::visit(
        [](auto const& value) -> simfil::Value
        {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Value, std::monostate>) {
                return simfil::Value::null();
            }
            else if constexpr (std::is_same_v<Value, std::string>) {
                return simfil::Value::make(std::string(value));
            }
            else {
                return simfil::Value::make(value);
            }
        },
        binding);
}

/**
 * Encode compile-time bindings without conflating types or adjacent names.
 * These keys identify programs in the process-local expression cache: native scalar
 * bytes and size_t lengths make this an in-process identity, not a wire format.
 */
std::string bindingCompileContext(std::map<std::string, FeatureLayerFilterBinding> const& bindings)
{
    std::string result;
    auto appendBytes = [&result](auto const& value)
    {
        auto bytes = std::bit_cast<std::array<char, sizeof(value)>>(value);
        result.append(bytes.data(), bytes.size());
    };
    for (auto const& [name, binding] : bindings) {
        appendBytes(name.size());
        result.append(name);
        result.push_back(static_cast<char>(binding.index()));
        std::visit(
            [&](auto const& value)
            {
                using Value = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<Value, std::string>) {
                    appendBytes(value.size());
                    result.append(value);
                }
                else if constexpr (!std::is_same_v<Value, std::monostate>) {
                    appendBytes(value);
                }
            },
            binding);
    }
    return result;
}

/** Map request scope onto LayerSchema's normalization scope domain. */
LayerSchema::SearchQueryRequestedScope requestedScopeForNormalization(FeatureLayerFilterScope scope)
{
    switch (scope) {
    case FeatureLayerFilterScope::Feature: return LayerSchema::SearchQueryRequestedScope::Feature;
    case FeatureLayerFilterScope::Attribute:
        return LayerSchema::SearchQueryRequestedScope::Attribute;
    case FeatureLayerFilterScope::Auto: return LayerSchema::SearchQueryRequestedScope::Auto;
    case FeatureLayerFilterScope::ShapePointAttribute:
    case FeatureLayerFilterScope::ShapePoint:
    case FeatureLayerFilterScope::Relation: break;
    }
    return LayerSchema::SearchQueryRequestedScope::Feature;
}

/** Map a normalized concrete scope back onto the filter protocol domain. */
FeatureLayerFilterScope concreteFilterScope(LayerSchema::SearchQueryConcreteScope scope)
{
    return scope == LayerSchema::SearchQueryConcreteScope::Attribute ?
        FeatureLayerFilterScope::Attribute :
        FeatureLayerFilterScope::Feature;
}

/** Resolve the serialized result scope of one requested channel. */
Scope terminalScope(FeatureLayerFilterChannel const& channel)
{
    if (channel.group_) {
        return Scope::Group;
    }
    switch (channel.scope_) {
    case FeatureLayerFilterScope::Feature:
    case FeatureLayerFilterScope::Auto: return Scope::Feature;
    case FeatureLayerFilterScope::Attribute: return Scope::Attribute;
    case FeatureLayerFilterScope::Relation: return Scope::Relation;
    case FeatureLayerFilterScope::ShapePointAttribute:
    case FeatureLayerFilterScope::ShapePoint: return Scope::ShapePoint;
    }
    return Scope::Feature;
}

tl::expected<void, simfil::Error>
validatePointSelectors(FeatureLayerPointSeriesOptions const& options)
{
    for (auto const* selector :
         {&options.attributeType_, &options.attributeLayerType_, &options.field_})
        if (*selector && (*selector)->empty())
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                "An explicit pointSeries selector must not be empty."});
    try {
        for (auto const* pattern : {&options.attributeType_, &options.attributeLayerType_})
            if (*pattern)
                (void)std::regex(**pattern);
    }
    catch (std::regex_error const& error) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            fmt::format("Invalid pointSeries attribute selector: {}", error.what())});
    }
    return {};
}

tl::expected<void, simfil::Error> validatePointGrid(FeatureLayerFilterChannel const& channel)
{
    if (channel.scope_ != FeatureLayerFilterScope::Feature || !channel.featureFields_.empty() ||
        channel.entryFilter_)
    {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            fmt::format(
                "Point-grid channel '{}' requires feature scope, empty featureFields, and "
                "no entryFilter.",
                channel.channelId_),
        });
    }
    auto const& origin = channel.group_->origin_;
    auto const& size = channel.group_->cellSize_;
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z) ||
        !std::isfinite(size.x) || !std::isfinite(size.y) || !std::isfinite(size.z) ||
        size.x <= 0.0 || size.y <= 0.0 || size.z <= 0.0)
    {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            fmt::format(
                "Point-grid channel '{}' requires finite origin and positive finite "
                "cellSize components.",
                channel.channelId_),
        });
    }
    return {};
}

}  // namespace

tl::expected<void, simfil::Error> FeatureLayerFilterChannel::validateScopeOptions() const
{
    if (pointSeries_ && scope_ != FeatureLayerFilterScope::ShapePointAttribute)
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            "pointSeries is valid only for shapepoint-attribute channels."});
    if (pointSeries_) {
        if (auto result = validatePointSelectors(*pointSeries_); !result)
            return result;
    }
    if (isShapePoint() && rewrite_) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            fmt::format(
                "Shape-point channel '{}' does not support search-query normalization.",
                channelId_)});
    }
    if (pointCloudMaxPoints_.has_value() &&
        (scope_ != FeatureLayerFilterScope::Feature || group_ || relation_ ||
         geometryTypes_ != (1U << static_cast<unsigned>(GeomType::Points))))
    {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            "Point-cloud sampling requires a feature-only point channel."});
    }
    if (geometryName_ && geometryName_->empty()) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            fmt::format("Filter channel '{}' has an empty concrete geometry name.", channelId_),
        });
    }
    if (!group_ && scope_ == FeatureLayerFilterScope::Feature && !entryFields_.empty()) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            fmt::format(
                "Feature channel '{}' must put every projection in featureFields.",
                channelId_),
        });
    }
    if (scope_ == FeatureLayerFilterScope::Relation) {
        if (!relation_) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                fmt::format("Relation channel '{}' requires relation options.", channelId_),
            });
        }
        if (rewrite_) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                fmt::format(
                    "Relation channel '{}' does not support search-query normalization.",
                    channelId_),
            });
        }
    }
    else if (relation_) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            fmt::format("Non-relation channel '{}' must not carry relation options.", channelId_),
        });
    }
    if (group_)
        return validatePointGrid(*this);
    return {};
}

tl::expected<void, simfil::Error>
FeatureLayerFilterRequest::validate(PartitionFeatureLayer const& sourceLayer) const
{
    if (channels_.empty()) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            "A filter request requires at least one channel.",
        });
    }

    std::set<std::string> channelIds;
    auto const layerInfo = sourceLayer.layerInfo();
    auto const canValidateTypes = layerInfo && !layerInfo->layerSchema()->featureTypes().empty();
    for (auto const& channel : channels_) {
        if (channel.relation_ && channel.relation_->incoming_) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                "Incoming inspection requires service-backed exact roots through POST /filter."});
        }
        if (channel.channelId_.empty()) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                "Filter channelId must not be empty.",
            });
        }
        if (!channelIds.insert(channel.channelId_).second) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                fmt::format("Duplicate filter channelId '{}'.", channel.channelId_),
            });
        }
        if (auto valid = channel.validateScopeOptions(); !valid)
            return valid;
        for (auto const& featureType : channel.featureTypes_) {
            if (featureType.empty()) {
                return tl::unexpected(simfil::Error{
                    simfil::Error::InvalidArguments,
                    fmt::format(
                        "Filter channel '{}' has an empty featureTypes entry.",
                        channel.channelId_),
                });
            }
            if (canValidateTypes && !layerInfo->layerSchema()->producesFeatureType(featureType)) {
                return tl::unexpected(simfil::Error{
                    simfil::Error::InvalidArguments,
                    fmt::format(
                        "Filter channel '{}' requested unknown feature type '{}' for layer '{}'.",
                        channel.channelId_,
                        featureType,
                        layerInfo->layerId_),
                });
            }
        }
    }
    return {};
}

namespace
{

/** Inspect the first result: only false, null, undefined, and an empty sequence reject. */
bool filterMatches(std::vector<simfil::Value> const& values)
{
    if (values.empty()) {
        return false;
    }
    auto const& value = values.front();
    if (value.isa(simfil::ValueType::Undef) || value.isa(simfil::ValueType::Null)) {
        return false;
    }
    if (value.isa(simfil::ValueType::Bool)) {
        return value.as<simfil::ValueType::Bool>();
    }
    return true;
}

/** Merge expression traces without losing aggregate counters or values. */
void mergeTraces(
    std::map<std::string, simfil::Trace>& target,
    std::map<std::string, simfil::Trace> source)
{
    for (auto&& [name, trace] : source) {
        target[name].append(std::move(trace));
    }
}

}  // namespace

std::vector<bool> FeatureLayerFilterRequest::activeChannels() const
{
    auto environment = makeEnvironment(simfil::Environment::WithNewStringCache);
    for (auto const& [name, value] : bindings_) {
        environment->constants.insert_or_assign(name, bindingValue(value));
    }
    auto constantPredicate = [&](std::optional<std::string> const& expression)
        -> std::optional<bool>
    {
        if (!expression) {
            return true;
        }
        environment->traces.clear();
        auto ast = simfil::compile(*environment, *expression, true);
        // An unknown result keeps the channel active so normal evaluation can
        // report failures and retain observable traces in the source context.
        if (!ast || !(*ast)->expr().constant() || !environment->traces.empty()) {
            return std::nullopt;
        }
        std::vector<simfil::Value> values;
        auto evaluated = (*ast)->expr().eval(
            simfil::Context(environment.get(), nullptr),
            simfil::Value::undef(),
            simfil::LambdaResultFn([&](simfil::Context, simfil::Value value) {
                values.push_back(std::move(value));
                return simfil::Continue;
            }));
        if (!evaluated || !environment->traces.empty()) {
            return std::nullopt;
        }
        return filterMatches(values);
    };

    std::vector<bool> result;
    result.reserve(channels_.size());
    for (auto const& channel : channels_) {
        auto feature = constantPredicate(channel.featureFilter_);
        bool active = feature != false;
        // An earlier, data-dependent predicate may have observable traces.
        // Only skip the entry phase when the earlier gate is also constant.
        if (feature == true && !channel.rewrite_ &&
            channel.scope_ != FeatureLayerFilterScope::Auto) {
            active = constantPredicate(channel.entryFilter_) != false;
        }
        result.push_back(active);
    }
    return result;
}

/** Deduplicates request-local issues while retaining occurrence counts. */
class FeatureLayerFilterRequest::Issues
{
public:
    /** Record one or more equivalent failures. */
    void
    add(std::string_view channelId,
        std::string_view expression,
        Scope scope,
        std::string message,
        uint64_t occurrences = 1)
    {
        auto& count = issues_[Key{
            std::string(channelId),
            std::string(expression),
            scope,
            std::move(message),
        }];
        if (std::numeric_limits<uint64_t>::max() - count < occurrences) {
            count = std::numeric_limits<uint64_t>::max();
        }
        else {
            count += occurrences;
        }
    }

    /** Add all accumulated issues to a completed subset layer. */
    void install(PartitionSubsetLayer& layer) const
    {
        for (auto const& [issue, count] : issues_) {
            layer.addIssue(FilterIssue{
                issue.channelId_,
                issue.expression_,
                issue.scope_,
                issue.message_,
                count,
            });
        }
    }

    /** Materialize accumulated issues for service-side coordination. */
    [[nodiscard]] std::vector<FilterIssue> values() const
    {
        std::vector<FilterIssue> result;
        result.reserve(issues_.size());
        for (auto const& [issue, count] : issues_) {
            result.push_back(FilterIssue{
                issue.channelId_,
                issue.expression_,
                issue.scope_,
                issue.message_,
                count,
            });
        }
        return result;
    }

private:
    /** Stable identity used to coalesce equivalent channel issues. */
    struct Key
    {
        std::string channelId_;
        std::string expression_;
        Scope scope_ = Scope::Feature;
        std::string message_;

        auto operator<=>(Key const&) const = default;
    };

    std::map<Key, uint64_t> issues_;
};

/** Owns one schema-aware SIMFIL environment, its bindings, and compiled programs. */
class FeatureLayerFilterRequest::ExpressionEvaluator
{
public:
    // A host-local point graph can reuse every numeric type ID of another host.
    // Pin the pool: neither a program nor a remembered failure may outlive its namespace.
    struct SchemaKey
    {
        simfil::SchemaType type;
        explicit SchemaKey(simfil::SchemaType const& root) : type(root.retain()) {}
        auto operator<=>(SchemaKey const& other) const
        {
            return std::pair{type.pool(), type.id()} <=>
                std::pair{other.type.pool(), other.type.id()};
        }
        bool operator==(SchemaKey const& other) const { return type == other.type; }
    };
    using ProgramKey = std::tuple<std::string, bool, SchemaKey>;

    /** Reuse only within one unchanged context; the key intentionally omits model identity. */
    using ValueCache = std::map<ProgramKey, std::vector<simfil::Value>>;

    /** One result sequence per expression, with failures retaining their expression index. */
    struct Projection
    {
        std::vector<std::vector<simfil::Value>> values_;
        std::vector<ProjectedValueError> errors_;

        /** Copy once into the output owner; never publish a partially copied expression. */
        std::vector<simfil::ModelNode::Ptr> materialize(
            PartitionSubsetLayer& target,
            std::string_view channelId,
            std::span<std::string const> expressions,
            Scope scope,
            Issues& issues)
        {
            std::vector<simfil::ModelNode::Ptr> result;
            result.reserve(values_.size());
            for (size_t index = 0; index < values_.size(); ++index) {
                auto copied = target.copyProjectedValues(values_[index], scope == Scope::ShapePoint);
                if (!copied) {
                    errors_.push_back(
                        {static_cast<uint32_t>(index), "materialization", copied.error().message});
                    issues.add(
                        channelId,
                        expressions[index],
                        scope,
                        fmt::format("Projection materialization failure: {}", copied.error().message));
                    result.push_back(target.newArray(1, true));
                    continue;
                }
                result.push_back(*copied);
            }
            return result;
        }
    };

    /** Distinguishes compilation failures from context-specific evaluation failures. */
    struct Failure
    {
        simfil::Error error_;
        bool compilation_ = false;
    };

    tl::expected<bool, Failure>
    selectsTerminalPoint(std::string const& filter, simfil::SchemaType const& schema)
    {
        auto compiled = program({filter, true, SchemaKey{schema}});
        if (!compiled)
            return tl::unexpected(compiled.error());
        auto& p = (*compiled)->second;
        if (!p.terminal.has_value()) {
            // Only classify ShapePoint predicates, once per bound (query, host schema).
            p.terminal = terminalComparison(p.root);
        }
        return *p.terminal != nullptr;
    }

    /** Create an evaluator without mutating the datasource-owned StringPool. */
    static tl::expected<std::unique_ptr<ExpressionEvaluator>, simfil::Error> create(
        PartitionFeatureLayer const& sourceLayer,
        std::map<std::string, FeatureLayerFilterBinding> const& bindings,
        std::map<std::string, simfil::Trace>& traces,
        SimfilExpressionCache& expressionCache)
    {
        auto sourceStrings = std::dynamic_pointer_cast<StringPool>(sourceLayer.strings());
        if (!sourceStrings) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InternalError,
                fmt::format(
                    "Feature layer '{}' does not use a mapget StringPool.",
                    sourceLayer.stringPoolId()),
            });
        }

        auto strings = std::make_shared<StringPool>(*sourceStrings);
        auto environment = makeEnvironment(strings);
        environment->setSchema(sourceLayer.layerSchema()->rootType());

        std::vector<std::pair<simfil::StringId, simfil::Value>> fields;
        fields.reserve(bindings.size());
        for (auto const& [name, binding] : bindings) {
            if (name.empty()) {
                return tl::unexpected(simfil::Error{
                    simfil::Error::InvalidArguments,
                    "Filter binding names must not be empty.",
                });
            }
            auto id = strings->emplace(name);
            if (!id) {
                return tl::unexpected(id.error());
            }
            auto value = bindingValue(binding);
            environment->constants.insert_or_assign(name, value);
            fields.emplace_back(*id, std::move(value));
        }

        return std::unique_ptr<ExpressionEvaluator>(new ExpressionEvaluator(
            std::move(environment),
            std::move(fields),
            traces,
            expressionCache,
            sourceLayer.layerSchema(),
            bindingCompileContext(bindings)));
    }

    /** Add request bindings to an existing overlay context. */
    void addBindings(simfil::model_ptr<simfil::OverlayNode>& context) const
    {
        for (auto const& [id, value] : bindings_) {
            context->set(id, value);
        }
    }

    /** Return a root context carrying all request bindings. */
    [[nodiscard]] simfil::ModelNode::Ptr context(simfil::ModelNode const& root) const
    {
        if (bindings_.empty()) {
            return simfil::ModelNode::Ptr(root);
        }
        auto result = simfil::model_ptr<simfil::OverlayNode>::make(simfil::Value::field(root));
        addBindings(result);
        return result;
    }

    /** Build the completed relation overlay consumed by relation expressions. */
    [[nodiscard]] simfil::model_ptr<simfil::OverlayNode>
    relationContext(FeatureLayerRelationDescriptor const& descriptor, bool twoway) const
    {
        auto result = simfil::model_ptr<simfil::OverlayNode>::make(
            simfil::Value::field(*descriptor.relation_));
        result->set(StringPool::OverlaySourceStr, simfil::Value::field(*descriptor.source_));
        result->set(StringPool::OverlayTargetStr, simfil::Value::field(*descriptor.target_));
        result->set(StringPool::OverlayTwowayStr, simfil::Value::make(twoway));
        result->set(
            StringPool::OverlayRelationIndexStr,
            simfil::Value::make(static_cast<int64_t>(descriptor.relationOrdinal_)));
        addBindings(result);
        return result;
    }

    /** Evaluate an optional predicate using native SIMFIL truth semantics. */
    [[nodiscard]] tl::expected<bool, Failure> filter(
        std::optional<std::string> const& expression,
        simfil::ModelNode const& context,
        simfil::SchemaType const& schema,
        simfil::Diagnostics* diagnostics = nullptr,
        ValueCache* valueCache = nullptr,
        uint32_t representedPoints = 1)
    {
        if (!expression) {
            return true;
        }
        auto values = evaluate(
            *expression, context, true, schema, diagnostics, valueCache, representedPoints);
        if (!values) {
            return tl::unexpected(values.error());
        }
        return filterMatches(*values);
    }

    /** Preserve every result; failures have an empty slot plus structured row/channel errors. */
    [[nodiscard]] Projection fields(
        std::string_view channelId,
        simfil::ModelNode const& context,
        simfil::SchemaType const& schema,
        std::span<std::string const> expressions,
        Scope scope,
        Issues& issues,
        ValueCache* valueCache = nullptr)
    {
        Projection result;
        result.values_.reserve(expressions.size());
        for (uint32_t index = 0; index < expressions.size(); ++index) {
            auto const& expression = expressions[index];
            auto evaluated = evaluate(expression, context, false, schema, nullptr, valueCache);
            if (!evaluated) {
                auto stage = evaluated.error().compilation_ ? "compilation" : "evaluation";
                result.errors_.push_back({index, stage, evaluated.error().error_.message});
                issues.add(
                    channelId,
                    expression,
                    scope,
                    fmt::format(
                        "Projection {} failure: {}",
                        stage,
                        evaluated.error().error_.message));
                result.values_.emplace_back();
                continue;
            }
            result.values_.push_back(std::move(*evaluated));
        }
        return result;
    }

private:
    struct Program
    {
        simfil::BoundExpression bound;
        simfil::Expr const& root; // Owned by the immutable AST retained by bound.
        std::optional<simfil::Expr const*> terminal; // Unchecked, unrecognized, or proven.

        void countRepresentedPoints(simfil::Diagnostics& diag, uint32_t count) const
        {
            // Every source point reads the same geometry and follows the same prefix.
            // Only the final equality differs: if reached, it is true exactly once.
            auto const equality = diag.exprIndex_.at((*terminal)->id());
            for (auto& field : diag.fieldData_) {
                field.hits *= count;
                field.evaluations *= count;
            }
            for (size_t i = 0; i < diag.comparisonData_.size(); ++i) {
                auto& comparison = diag.comparisonData_[i];
                comparison.evaluations *= count;
                if (i == equality)
                    comparison.falseResults += comparison.trueResults * (count - 1);
                else {
                    comparison.trueResults *= count;
                    comparison.falseResults *= count;
                }
            }
        }
    };
    using Programs = std::map<ProgramKey, Program>;

    /** Construct only after create() has validated and installed all bindings. */
    ExpressionEvaluator(
        std::unique_ptr<simfil::Environment> environment,
        std::vector<std::pair<simfil::StringId, simfil::Value>> bindings,
        std::map<std::string, simfil::Trace>& traces,
        SimfilExpressionCache& expressionCache,
        simfil::model_ptr<LayerSchema> schemaIdentity,
        std::string compileContext)
        : environment_(std::move(environment)),
          bindings_(std::move(bindings)),
          traces_(traces),
          expressionCache_(expressionCache),
          schemaIdentity_(schemaIdentity),
          compileContext_(std::move(compileContext))
    {
    }

    static bool sameOp(simfil::Expr const& left, simfil::Expr const& right)
    {
        return typeid(left) == typeid(right) && left.numChildren() == right.numChildren();
    }

    bool
    matchesTerminalPattern(simfil::Expr const& node, simfil::Expr const& expected, bool nameLiteral)
        const
    {
        if (!sameOp(node, expected))
            return false;
        if (node.numChildren() != 0) {
            for (size_t i = 0; i < node.numChildren(); ++i)
                if (!matchesTerminalPattern(*node.childAt(i), *expected.childAt(i), nameLiteral))
                    return false;
            return true;
        }
        if (!expected.constant())
            return node.toString() == expected.toString();  // Both are literal field names.
        // Match a typed constant, not its printed form: "1", a regexp and integer 1 differ.
        bool matches = false;
        auto result = node.eval(
            simfil::Context(environment_.get(), nullptr),
            simfil::Value::undef(),
            simfil::LambdaResultFn(
                [&matches, nameLiteral](simfil::Context, simfil::Value v)
                {
                    matches = nameLiteral ?
                        v.isa(simfil::ValueType::String) :
                        v.isa(simfil::ValueType::Int) && v.as<simfil::ValueType::Int>() == 1;
                    return simfil::Stop;
                }));
        return result && matches;
    }

    /** Recognize only the actual, post-rewrite SIMFIL operations: zero or more
     * geometry-name exclusions followed by the terminal index equality. Looking at
     * query text alone would miss constants, schema rewrites and short-circuit order.
     */
    simfil::Expr const* terminalComparison(simfil::Expr const& root) const
    {
        if (environment_->findConstant("$pointIndex") || environment_->findConstant("$pointCount") ||
            environment_->findConstant("$geometry"))
            return nullptr;
        // SIMFIL exposes tree traversal but not its concrete operator classes in
        // public headers. Compile the template once to obtain those operator identities.
        static auto const pattern = []
        {
            simfil::Environment env(simfil::Environment::WithNewStringCache);
            return simfil::compile(
                env, R"(not any($geometry.geometryName == "") and $pointIndex == $pointCount - 1)");
        }();
        if (!pattern || !sameOp(root, (*pattern)->expr()) || root.numChildren() != 1)
            return nullptr;
        auto const& conjunction = *(*pattern)->expr().childAt(0);
        if (conjunction.numChildren() != 2)
            return nullptr;
        auto const& exclusion = *conjunction.childAt(0);
        auto const& equality = *conjunction.childAt(1);
        auto const* tail = root.childAt(0).get();
        if (sameOp(*tail, conjunction)) {
            auto prefix = tail->childAt(0).get();
            tail = tail->childAt(1).get();
            while (sameOp(*prefix, conjunction)) {
                if (!matchesTerminalPattern(*prefix->childAt(1), exclusion, true))
                    return nullptr;
                prefix = prefix->childAt(0).get();
            }
            if (!matchesTerminalPattern(*prefix, exclusion, true))
                return nullptr;
        }
        return matchesTerminalPattern(*tail, equality, false) ? tail : nullptr;
    }

    bool isDirectContextField(std::string_view expression, simfil::SchemaType const& schema) const
    {
        // Recursive shorthand skips lookup-only overlay fields. Parentheses around a
        // standalone context name do not turn it into a recursive search.
        if (!schema || expression.find('$') == std::string_view::npos ||
            expression.find_first_of(".[") != std::string_view::npos)
            return false;
        auto const& dictionary = schema.pool()->dictionary();
        auto id = expression.starts_with('$') ?
            dictionary.get(expression) :
            simfil::StringPool::Empty;
        if (!id) {
            auto symbol = simfil::standaloneQuerySymbol(*environment_, expression);
            if (!symbol || !*symbol || !(**symbol).starts_with('$'))
                return false;
            id = dictionary.get(**symbol);
        }
        return id && schema.fieldType(id);
    }

    /** Bind the very same cached program for candidate selection and evaluation. */
    tl::expected<Programs::iterator, Failure> program(ProgramKey key)
    {
        auto const& [expression, anyMode, schema] = key;
        auto const& rootSchema = schema.type;
        if (environment_->schema() != rootSchema)
            environment_->setSchema(rootSchema);
        auto found = programs_.find(key);
        if (found == programs_.end()) {
            simfil::CompileOptions options{
                .any = anyMode,
                .rewriteMode = simfil::RewriteMode::Schema,
                .rootSchema = rootSchema,
            };
            if (isDirectContextField(expression, rootSchema))
                options.rewriteMode = simfil::RewriteMode::None;
            auto ast = expressionCache_.getOrCompile(
                expression,
                options,
                schemaIdentity_,
                compileContext_,
                [&] { return simfil::compile(*environment_, expression, options); });
            if (!ast) {
                return tl::unexpected(Failure{ast.error(), true});
            }
            Program compiled{simfil::BoundExpression(*ast, *environment_), (*ast)->expr(), {}};
            found = programs_.emplace(std::move(key), std::move(compiled)).first;
        }
        return found;
    }

    [[nodiscard]] tl::expected<std::vector<simfil::Value>, Failure> evaluate(
        std::string_view expression,
        simfil::ModelNode const& context,
        bool anyMode,
        simfil::SchemaType const& rootSchema,
        simfil::Diagnostics* diagnostics,
        ValueCache* valueCache,
        uint32_t representedPoints = 1)
    {
        ProgramKey key{std::string(expression), anyMode, SchemaKey{rootSchema}};
        if (valueCache && !diagnostics) {
            if (auto cached = valueCache->find(key); cached != valueCache->end())
                return cached->second;
        }
        auto compiled = program(std::move(key));
        if (!compiled)
            return tl::unexpected(compiled.error());
        auto found = *compiled;
        environment_->warnings.clear();
        environment_->traces.clear();
        simfil::Diagnostics expressionDiagnostics;
        tl::expected<std::vector<simfil::Value>, simfil::Error> values;
        try {
            // SIMFIL invokes nested expression callbacks through noexcept
            // functions. Surface any deferred point-model error at this slot.
            PointQueryError::Capture pointErrors;
            if (anyMode) {
                values =
                    found->second.bound.eval(context, diagnostics ? &expressionDiagnostics : nullptr);
            }
            else {
                simfil::EvaluationOptions limits;
                limits.maxResults = 100000;
                limits.maxWork = 1000000;
                auto summary = found->second.bound.eval(
                    context,
                    simfil::LambdaResultFn(
                        [&](simfil::Context, simfil::Value value)
                        {
                            values->push_back(std::move(value));
                            return simfil::Continue;
                        }),
                    limits,
                    diagnostics ? &expressionDiagnostics : nullptr);
                if (!summary) {
                    values = tl::unexpected(summary.error());
                }
                else if (summary->reason != simfil::EvaluationSummary::Reason::Complete) {
                    values = tl::unexpected(simfil::Error{
                        simfil::Error::RuntimeError,
                        "Projection evaluation budget exceeded; no partial results were "
                        "published."});
                }
            }
            pointErrors.rethrowIfFailed();
        }
        catch (PointQueryError const& error) {
            // A malformed or ambiguous point field affects this expression only.
            // Independent measurements at the same vertex still project normally.
            values = tl::unexpected(simfil::Error{simfil::Error::RuntimeError, error.what()});
        }
        if (!values) {
            environment_->traces.clear();
            return tl::unexpected(Failure{std::move(values.error()), false});
        }

        auto expressionTraces = std::move(environment_->traces);
        environment_->traces.clear();
        auto const hasTraces = !expressionTraces.empty();
        mergeTraces(traces_, std::move(expressionTraces));

        // Raw diagnostics carry AST-local expression indexes and can only be
        // combined when every evaluation used the same compiled program.
        if (diagnostics &&
            (diagnostics->exprIndex_.empty() ||
             std::ranges::equal(diagnostics->exprIndex_, expressionDiagnostics.exprIndex_)))
        {
            if (representedPoints > 1)
                found->second.countRepresentedPoints(expressionDiagnostics, representedPoints);
            diagnostics->append(expressionDiagnostics);
        }

        // Trace-bearing expressions are intentionally re-evaluated so each
        // channel retains its own observable trace behavior.
        if (valueCache && !diagnostics && !hasTraces) {
            // The programs map owns the key after a first-use compilation.
            valueCache->emplace(found->first, *values);
        }
        return std::move(*values);
    }

    std::unique_ptr<simfil::Environment> environment_;
    std::vector<std::pair<simfil::StringId, simfil::Value>> bindings_;
    std::map<std::string, simfil::Trace>& traces_;
    SimfilExpressionCache& expressionCache_;
    simfil::model_ptr<LayerSchema> schemaIdentity_ = nullptr;
    std::string compileContext_;
    Programs programs_;
};

/** Owns the complete evaluation lifecycle for one immutable source tile. */
class FeatureLayerFilterRequest::SourceEvaluation
{
public:
    /** Validate and execute one source-major filter pass. */
    static tl::expected<FeatureLayerFilterSourceResult, simfil::Error>
    run(FeatureLayerFilterRequest const& request,
        PartitionFeatureLayer const& sourceLayer,
        bool materializeOutput,
        std::span<FeatureLayerFilterRoot const> exactRoots,
        FeatureLayerFilterCancellationCheck const& cancellationCheck,
        SimfilExpressionCache& expressionCache);

private:
    /** Accepted feature-scope candidate awaiting output materialization. */
    struct FeatureCandidate
    {
        model_ptr<Feature> feature_;
        ExpressionEvaluator::Projection featureValues_;
    };

    /** Accepted attribute-validity candidate awaiting output materialization. */
    struct AttributeCandidate
    {
        model_ptr<Feature> feature_;
        model_ptr<Attribute> attribute_;
        model_ptr<Validity> validity_;
        std::string attributeLayer_;
        uint32_t attributeIndex_ = AttributeValidityEntry::InvalidAttributeIndex;
        bool hasValidity_ = false;
        uint32_t validityIndex_ = 0;
        uint32_t validityCount_ = 1;
        ExpressionEvaluator::Projection hostValues_;
        ExpressionEvaluator::Projection entryValues_;
    };

    /** Feature admitted as a root for deferred stored-relation traversal. */
    struct RelationRoot
    {
        model_ptr<Feature> feature_;
        size_t rootOrdinal_ = 0;
        bool exact_ = false;
    };

    /** Resolve the output field once per feature type and geometry in this channel.
     * Several declarations can contribute the same field at an attachment. Only
     * distinct output names require a choice from the caller. */
    struct SampleBindings
    {
        using Site = std::pair<std::string_view, std::string_view>;
        using Selection = std::map<Site, std::string_view>;
        using Key = std::tuple<std::string_view, GeomType, std::optional<std::string_view>>;
        std::optional<std::regex> layer;
        std::optional<std::regex> name;
        std::map<Key, Selection> cache;

        explicit SampleBindings(std::optional<FeatureLayerPointSeriesOptions> const& options)
        {
            if (options && options->attributeLayerType_)
                layer.emplace(*options->attributeLayerType_);
            if (options && options->attributeType_)
                name.emplace(*options->attributeType_);
        }

        Selection const& resolve(
            FeatureLayerFilterChannel const& definition,
            LayerSchema const& schema,
            std::string_view feature,
            Geometry const& geometry,
            Issues& issues)
        {
            auto [slot, inserted] =
                cache.try_emplace(Key{feature, geometry.geomType(), geometry.name()});
            if (!inserted)
                return slot->second;
            std::map<Site, std::set<std::string_view>> choices;
            for (auto const& decl : schema.pointSeries()) {
                if (decl.featureType_ != feature || decl.geometryType_ != geometry.geomType() ||
                    (decl.geometryName_ && decl.geometryName_ != geometry.name()) ||
                    (layer && !std::regex_match(decl.attributeLayer_, *layer)) ||
                    (name && !std::regex_match(decl.attribute_, *name)))
                    continue;
                for (auto const& field : decl.fields_)
                    if (!definition.pointSeries_ || !definition.pointSeries_->field_ ||
                        *definition.pointSeries_->field_ == field.name_)
                        choices[{decl.attributeLayer_, decl.attribute_}].insert(field.name_);
            }
            for (auto const& [site, names] : choices) {
                if (names.size() == 1) {
                    slot->second.try_emplace(site, *names.begin());
                    continue;
                }
                std::string list;
                for (auto field : names) {
                    if (!list.empty())
                        list += ", ";
                    list += field;
                }
                issues.add(
                    definition.channelId_,
                    "pointSeries.field",
                    Scope::ShapePoint,
                    fmt::format(
                        "Select a pointSeries.field for {}/{}: {}",
                        site.first,
                        site.second,
                        list));
            }
            return slot->second;
        }
    };

    /** Mutable state for one normalized channel during a source-tile pass. */
    struct Channel
    {
        FeatureLayerFilterChannel definition_;
        Scope terminalScope_ = Scope::Feature;
        model_ptr<TileSubsetChannel> output_;
        std::set<std::string> featureTypes_;
        bool filterCompilationFailed_ = false;
        bool active_ = true;

        std::vector<FeatureCandidate> featureCandidates_;
        std::vector<AttributeCandidate> attributeCandidates_;
        std::vector<FeatureLayerPointGroupMember> pointGroupMembers_;
        std::vector<RelationRoot> relationRoots_;
        std::vector<FeatureLayerRelationDescriptor> relationDescriptors_;
        // Shape rows are emitted as each vertex is visited. A predicate compiled
        // against one feature type can fail even when another type is valid.
        std::set<std::pair<Scope, ExpressionEvaluator::SchemaKey>> rejectedPointFilterSchemas_;
        std::unique_ptr<SampleBindings> sampleBindings_;

        bool rejectsPointSchema(Scope scope, simfil::SchemaType const& schema) const
        {
            // Successful channels need no pool lease just to check an empty rejection cache.
            return !rejectedPointFilterSchemas_.empty() &&
                rejectedPointFilterSchemas_
                    .contains({scope, ExpressionEvaluator::SchemaKey{schema}});
        }
    };

    using FeatureIdCacheKey = std::pair<simfil::Model const*, uint32_t>;

    /** Hash source model identity and node address without publishing a cache key type. */
    struct FeatureIdCacheHash
    {
        size_t operator()(FeatureIdCacheKey const& key) const noexcept
        {
            auto result = std::hash<simfil::Model const*>{}(key.first);
            result ^= std::hash<uint32_t>{}(key.second) + 0x9e3779b9U + (result << 6U) +
                (result >> 2U);
            return result;
        }
    };

    using FeatureIdCache =
        std::unordered_map<FeatureIdCacheKey, model_ptr<FeatureId>, FeatureIdCacheHash>;

    /** Capture one source pass after run() has validated its external inputs. */
    SourceEvaluation(
        FeatureLayerFilterRequest const& request,
        PartitionFeatureLayer const& sourceLayer,
        bool materializeOutput,
        std::span<FeatureLayerFilterRoot const> exactRoots,
        FeatureLayerFilterCancellationCheck const& cancellationCheck,
        SimfilExpressionCache& expressionCache)
        : request_(request),
          sourceLayer_(sourceLayer),
          materializeOutput_(materializeOutput),
          exactRoots_(exactRoots),
          cancellation_(cancellationCheck),
          expressionCache_(expressionCache),
          collectEntryFilterDiagnostics_(request.channels_.size() == 1)
    {
    }

    /** Allocate the optional output model and normalize requested channels. */
    void prepare();

    /** Traverse source features once and offer each candidate to every channel. */
    void scanFeatures();

    /** Evaluate one feature against every applicable channel. */
    void scanFeature(model_ptr<Feature> const& feature, size_t sourceFeatureOrdinal);

    // Different style channels can read different fields on the same geometry.
    // Keep its point-series indexes until every channel has visited this host.
    struct PointScan;
    struct AttributeScan;
    using ShapePointRanges = std::vector<std::optional<ShapePointRange>>;

    /** Stream accepted original vertices directly into the unpublished subset. */
    void scanShapePoints(
        model_ptr<Feature> const& feature,
        simfil::ModelNode const& featureContext,
        simfil::SchemaType const& featureSchema,
        Channel& channel,
        ExpressionEvaluator::ValueCache& featureEvaluations,
        ShapePointRanges& ranges);

    /** Evaluate every attribute validity context for one accepted host feature. */
    void scanAttributes(
        model_ptr<Feature> const& feature,
        simfil::ModelNode const& featureContext,
        simfil::SchemaType const& featureSchema,
        Channel& channel,
        ExpressionEvaluator::ValueCache& featureEvaluations);

    /** Add exact relation roots after the ordinary source-major pass. */
    void scanExactRoots();

    /** Collect deferred operators, materialize channels, and build the source result. */
    FeatureLayerFilterSourceResult finish();

    /** Return whether a feature is admitted by a channel's type set. */
    [[nodiscard]] static bool
    featureTypeAllowed(model_ptr<Feature> const& feature, Channel const& channel);

    /** Report a rejected predicate and stop revisiting a failed compilation. */
    void rejectFilterCandidate(
        Channel& channel,
        std::optional<std::string> const& expression,
        Scope scope,
        ExpressionEvaluator::Failure const& failure,
        simfil::SchemaType const& rootSchema = {},
        uint32_t occurrences = 1);

    /** Collect one feature's representative point in every addressed grid cell. */
    void collectPointGroupMembers(
        model_ptr<Feature> const& feature,
        size_t channelIndex,
        Channel& channel);

    /** Expand admitted source-local recursive relation roots into portable target
     * descriptors, leaving unresolved targets for the service.
     */
    void collectStoredRelationDescriptors(size_t channelIndex, Channel& channel);

    /** Copy one selected attribute validity geometry into the output model. */
    [[nodiscard]] model_ptr<GeometryCollection> copyAttributeGeometry(
        AttributeCandidate const& candidate,
        Channel const& channel,
        uint32_t* transitionPivotIndex);

    /** Materialize source-local candidates for one completed channel. */
    void materializeChannel(Channel& channel, FeatureIdCache& featureIds);

    /** Reuse copied FeatureIds within one source-local result model. */
    [[nodiscard]] model_ptr<FeatureId>
    copyFeatureId(model_ptr<FeatureId> const& source, FeatureIdCache& cache);

    FeatureLayerFilterRequest const& request_;
    PartitionFeatureLayer const& sourceLayer_;
    bool materializeOutput_ = false;
    std::span<FeatureLayerFilterRoot const> exactRoots_;
    CancellationProbe cancellation_;
    SimfilExpressionCache& expressionCache_;
    std::map<std::string, simfil::Trace> traces_;
    std::unique_ptr<ExpressionEvaluator> evaluator_;
    PartitionSubsetLayer::Ptr resultLayer_;
    Issues issues_;
    std::vector<Channel> channels_;
    FeatureIdCache featureIds_;
    simfil::Diagnostics diagnostics_;
    bool collectEntryFilterDiagnostics_ = false;
};

void FeatureLayerFilterRequest::SourceEvaluation::rejectFilterCandidate(
    Channel& channel,
    std::optional<std::string> const& expression,
    Scope scope,
    ExpressionEvaluator::Failure const& failure,
    simfil::SchemaType const& rootSchema,
    uint32_t occurrences)
{
    issues_.add(
        channel.definition_.channelId_,
        expression.value_or("true"),
        scope,
        fmt::format(
            "{} failure: {}",
            failure.compilation_ ? "Filter compilation" : "Filter evaluation",
            failure.error_.message),
        occurrences);
    if (failure.compilation_) {
        if (channel.definition_.isShapePoint()) {
            channel.rejectedPointFilterSchemas_
                .emplace(scope, ExpressionEvaluator::SchemaKey{rootSchema});
            return;
        }
        channel.filterCompilationFailed_ = true;
        channel.featureCandidates_.clear();
        channel.attributeCandidates_.clear();
        channel.pointGroupMembers_.clear();
        channel.relationRoots_.clear();
        channel.relationDescriptors_.clear();
    }
}

/** Return whether one source geometry passes a channel's type/name selector. */
static bool geometrySelected(
    model_ptr<Geometry> const& geometry,
    uint32_t geometryTypes,
    std::optional<std::string> const& geometryName)
{
    auto const typeIndex = static_cast<std::underlying_type_t<GeomType>>(geometry->geomType());
    if (typeIndex >= 32 || (geometryTypes & (uint32_t{1} << typeIndex)) == 0) {
        return false;
    }
    if (!geometryName) {
        return true;
    }
    auto const candidateName = geometry->name();
    return candidateName && *candidateName == *geometryName;
}

/** Quantize one point coordinate into a signed point-grid cell coordinate. */
static std::optional<int64_t>
pointGroupCoordinate(double coordinate, double origin, double cellSize)
{
    auto const value = std::floor((coordinate - origin) / cellSize);
    if (!std::isfinite(value) || value < static_cast<double>(std::numeric_limits<int64_t>::min()) ||
        value > static_cast<double>(std::numeric_limits<int64_t>::max()))
    {
        return std::nullopt;
    }
    return static_cast<int64_t>(value);
}

void FeatureLayerFilterRequest::SourceEvaluation::collectPointGroupMembers(
    model_ptr<Feature> const& feature,
    size_t channelIndex,
    Channel& channel)
{
    auto const& definition = channel.definition_;
    auto const& group = *definition.group_;
    std::map<FeatureLayerPointGroupKey, FeatureLayerPointGroupMember> membersByCell;

    auto geometries = feature->geomOrNull();
    if (!geometries) {
        return;
    }
    uint32_t geometryOrdinal = 0;
    geometries->forEachGeometry(
        [&](model_ptr<Geometry> const& geometry)
        {
            auto const thisGeometryOrdinal = geometryOrdinal++;
            if (geometry->geomType() != GeomType::Points ||
                !geometrySelected(geometry, definition.geometryTypes_, definition.geometryName_))
            {
                return true;
            }

            for (uint32_t pointOrdinal = 0; pointOrdinal < geometry->numPoints(); ++pointOrdinal) {
                auto const point = geometry->pointAt(pointOrdinal);
                auto x = pointGroupCoordinate(point.x, group.origin_.x, group.cellSize_.x);
                auto y = pointGroupCoordinate(point.y, group.origin_.y, group.cellSize_.y);
                auto z = pointGroupCoordinate(point.z, group.origin_.z, group.cellSize_.z);
                if (!x || !y || !z) {
                    issues_.add(
                        definition.channelId_,
                        "<point-grid-key>",
                        Scope::Group,
                        "Point-grid coordinate exceeds signed 64-bit range.");
                    continue;
                }
                FeatureLayerPointGroupKey key{
                    *x,
                    *y,
                    *z,
                };
                // Geometry and point traversal are ordinal, so the first
                // insertion is the fixed representative candidate for this
                // feature in this cell.
                membersByCell.try_emplace(
                    key,
                    FeatureLayerPointGroupMember{
                        channelIndex,
                        key,
                        feature,
                        point,
                        thisGeometryOrdinal,
                        pointOrdinal,
                        geometry->name() ? std::optional<std::string>{*geometry->name()} :
                                           std::nullopt,
                    });
            }
            return true;
        });

    for (auto& [_, member] : membersByCell) {
        channel.pointGroupMembers_.push_back(std::move(member));
    }
}

void FeatureLayerFilterRequest::SourceEvaluation::collectStoredRelationDescriptors(
    size_t channelIndex,
    Channel& channel)
{
    if (!channel.definition_.relation_) {
        return;
    }

    std::optional<std::regex> namePattern;
    if (auto const& pattern = channel.definition_.relation_->relationNamePattern_) {
        try {
            namePattern.emplace(*pattern, std::regex::ECMAScript);
        }
        catch (std::regex_error const& error) {
            issues_.add(
                channel.definition_.channelId_,
                *pattern,
                Scope::Relation,
                fmt::format(
                    "Relation-name regular expression compilation failed: {}",
                    error.what()));
            return;
        }
    }

    std::deque<RelationRoot> pending(channel.relationRoots_.begin(), channel.relationRoots_.end());
    std::set<std::string> visitedFeatures;
    auto const& entryFilter = channel.definition_.entryFilter_;
    // A token-boundary text check gates preflight without parsing the expression.
    // A matching spelling inside a string also defers evaluation until resolution.
    auto referencesResolvedTarget = [](std::string_view expression)
    {
        auto containsIdentifier = [&](std::string_view identifier)
        {
            auto isIdentifierCharacter = [](char character)
            {
                auto const value = static_cast<unsigned char>(character);
                return std::isalnum(value) || character == '_' || character == '$';
            };
            for (size_t offset = expression.find(identifier); offset != std::string_view::npos;
                 offset = expression.find(identifier, offset + identifier.size()))
            {
                auto const beginsIdentifier = offset == 0 ||
                    !isIdentifierCharacter(expression[offset - 1]);
                auto const end = offset + identifier.size();
                auto const endsIdentifier = end == expression.size() ||
                    !isIdentifierCharacter(expression[end]);
                if (beginsIdentifier && endsIdentifier) {
                    return true;
                }
            }
            return false;
        };
        return containsIdentifier("$target") || containsIdentifier("$twoway");
    };
    auto const canPreflightEntryFilter = entryFilter && !referencesResolvedTarget(*entryFilter);

    while (!pending.empty()) {
        auto current = std::move(pending.front());
        pending.pop_front();
        if (!current.feature_) {
            continue;
        }
        auto const sourceIdentity = current.feature_->id()->toString();
        if (!visitedFeatures.insert(sourceIdentity).second) {
            continue;
        }

        for (uint32_t relationOrdinal = 0; relationOrdinal < current.feature_->numRelations();
             ++relationOrdinal)
        {
            auto relation = current.feature_->getRelation(relationOrdinal);
            if (!relation ||
                (namePattern &&
                 !std::regex_match(relation->name().begin(), relation->name().end(), *namePattern)))
            {
                continue;
            }

            if (canPreflightEntryFilter) {
                // Most style visibility predicates depend only on bindings or
                // the stored relation/source. Reject them before locating and
                // loading a target tile; only $target and $twoway require the
                // completed cross-tile relation context.
                auto context =
                    simfil::model_ptr<simfil::OverlayNode>::make(simfil::Value::field(*relation));
                context->set(StringPool::OverlaySourceStr, simfil::Value::field(*current.feature_));
                context->set(
                    StringPool::OverlayRelationIndexStr,
                    simfil::Value::make(static_cast<int64_t>(relationOrdinal)));
                evaluator_->addBindings(context);
                auto entryMatch = evaluator_->filter(
                    entryFilter,
                    *context,
                    relation->schemaType());
                if (!entryMatch) {
                    rejectFilterCandidate(
                        channel,
                        entryFilter,
                        Scope::Relation,
                        entryMatch.error());
                    return;
                }
                if (!*entryMatch) {
                    continue;
                }
            }

            auto targetId = relation->target();
            if (!targetId) {
                issues_.add(
                    channel.definition_.channelId_,
                    "<relation-target>",
                    Scope::Relation,
                    fmt::format(
                        "Relation {} on feature '{}' has no target identity.",
                        relationOrdinal,
                        sourceIdentity));
                continue;
            }

            auto localTarget = sourceLayer_.find(targetId->typeId(), targetId->keyValuePairs());
            channel.relationDescriptors_.push_back(FeatureLayerRelationDescriptor{
                .channelIndex_ = channelIndex,
                .source_ = current.feature_,
                .relation_ = relation,
                .relationOrdinal_ = relationOrdinal,
                .targetTypeId_ = std::string(targetId->typeId()),
                .targetFeatureId_ = castToKeyValue(targetId->keyValuePairs()),
                .target_ = localTarget,
                .targetTileKey_ = localTarget ?
                    std::optional<MapPartitionKey>{MapPartitionKey(localTarget->model())} :
                    std::nullopt,
                .rootOrdinal_ = current.rootOrdinal_,
                .exactRoot_ = current.exact_,
                .entryFilterPreflighted_ = canPreflightEntryFilter,
            });

            if (channel.definition_.relation_->recursive_ && localTarget) {
                pending.push_back(RelationRoot{
                    localTarget,
                    current.rootOrdinal_,
                    current.exact_,
                });
            }
        }
    }
}

/**
 * Copy geometry data into the subset owner.
 * Retained GLTF indices refer to the output tile's attachment. Disable preservation
 * for foreign indices to copy their bounds as AABBs instead.
 */
static model_ptr<Geometry> copyGeometry(
    PartitionSubsetLayer& target,
    model_ptr<Geometry> const& source,
    bool preserveGltfNodeIndex = true,
    bool* downgradedGltfNodeIndex = nullptr)
{
    auto const targetType = source->geomType() == GeomType::GltfNodeIndex &&
            !preserveGltfNodeIndex ?
        GeomType::AABB :
        source->geomType();
    auto copied = target.newGeometry(targetType, std::max<size_t>(1, source->numPoints()), false);
    switch (source->geomType()) {
    case GeomType::AABB:
        copied->setAabb(source->aabbOrigin(), source->aabbSize());
        break;
    case GeomType::GltfNodeIndex:
        if (preserveGltfNodeIndex) {
            copied->setGltfNodeIndex(source->gltfNodeIndex());
            copied->setGltfNodeBounds(source->gltfNodeAabbOrigin(), source->gltfNodeAabbSize());
        }
        else {
            copied->setAabb(source->gltfNodeAabbOrigin(), source->gltfNodeAabbSize());
            if (downgradedGltfNodeIndex) {
                *downgradedGltfNodeIndex = true;
            }
        }
        break;
    default:
        source->forEachPoint(
            [&](Point const& point)
            {
                copied->append(point);
                return true;
            });
        if (source->geomType() == GeomType::Polygon && source->numPolygonRings() > 1) {
            std::vector<uint32_t> ringStarts;
            ringStarts.reserve(source->numPolygonRings());
            for (uint32_t index = 0; index < source->numPolygonRings(); ++index) {
                ringStarts.push_back(source->polygonRingStart(index));
            }
            copied->setPolygonRingStarts(ringStarts);
        }
        break;
    }
    copied->setName(source->name());
    return copied;
}

/** Copy selected geometries while optionally downgrading foreign GLTF nodes. */
static model_ptr<GeometryCollection> copyGeometryCollection(
    PartitionSubsetLayer& target,
    model_ptr<GeometryCollection> const& source,
    uint32_t geometryTypes,
    std::optional<std::string> const& geometryName,
    bool preserveGltfNodeIndex = true,
    bool* downgradedGltfNodeIndex = nullptr)
{
    auto copied = target.newGeometryCollection(
        source ? std::max<size_t>(1, source->numGeometries()) : 1,
        false);
    if (!source) {
        return copied;
    }
    source->forEachGeometry(
        [&](model_ptr<Geometry> const& geometry)
        {
            if (geometrySelected(geometry, geometryTypes, geometryName)) {
                copied->addGeometry(
                    copyGeometry(target, geometry, preserveGltfNodeIndex, downgradedGltfNodeIndex));
            }
            return true;
        });
    return copied;
}

/** Sample one object's geometries together, before allocating subset point storage. */
static model_ptr<GeometryCollection> copyPointCloudGeometry(
    PartitionSubsetLayer& target,
    model_ptr<GeometryCollection> const& source,
    std::optional<std::string> const& name,
    uint32_t quota)
{
    auto selected = PointCloudGeometrySample::build(source, quota, name);
    auto info = target.info();
    target.setInfo(
        "PointCloud/SourceRecords",
        info.value<uint64_t>("PointCloud/SourceRecords", 0) + selected.sourceCount);
    target.setInfo(
        "PointCloud/DeliveredRecords",
        info.value<uint64_t>("PointCloud/DeliveredRecords", 0) + selected.records.size());
    target.setInfo("PointCloud/Representation", "visualization/proportional-v1");

    // The sampler keeps selected records in geometry order, so each contiguous
    // address run becomes one output geometry without another temporary point array.
    size_t geometryCount = 0;
    uint32_t previousAddress = 0;
    for (auto const& record : selected.records) {
        if (!geometryCount || record.geometryAddress != previousAddress)
            ++geometryCount;
        previousAddress = record.geometryAddress;
    }
    auto copied = target.newGeometryCollection(std::max<size_t>(1, geometryCount), false);
    if (!source)
        return copied;

    size_t cursor = 0;
    source->forEachGeometry(
        [&](auto const& geometry)
        {
            size_t const first = cursor;
            while (cursor < selected.records.size() &&
                   selected.records[cursor].geometryAddress == geometry->addr().value_)
                ++cursor;

            if (cursor != first) {
                auto points = target.newGeometry(GeomType::Points, cursor - first, true);
                points->setName(geometry->name());
                for (size_t index = first; index < cursor; ++index)
                    points->append(selected.records[index].point);
                copied->addGeometry(points);
            }
            return true;
        });
    return copied;
}

/** Materialize a computed self-contained geometry using channel selectors. */
static model_ptr<GeometryCollection> copySelfContainedGeometry(
    PartitionSubsetLayer& target,
    SelfContainedGeometry const& source,
    std::optional<std::string_view> sourceName,
    uint32_t geometryTypes,
    std::optional<std::string> const& geometryName)
{
    auto copied = target.newGeometryCollection(1, false);
    auto const typeIndex = static_cast<std::underlying_type_t<GeomType>>(source.geomType_);
    if (source.points_.empty() || typeIndex >= 32 ||
        (geometryTypes & (uint32_t{1} << typeIndex)) == 0 ||
        (geometryName && (!sourceName || *sourceName != *geometryName)))
    {
        return copied;
    }

    auto geometry =
        target.newGeometry(source.geomType_, std::max<size_t>(1, source.points_.size()), false);
    switch (source.geomType_) {
    case GeomType::AABB:
        if (source.points_.size() >= 2) {
            geometry->setAabb(source.points_[0], source.points_[1]);
        }
        break;
    case GeomType::GltfNodeIndex: return copied;
    default:
        for (auto const& point : source.points_) {
            geometry->append(point);
        }
        if (source.geomType_ == GeomType::Polygon && source.polygonRingStarts_.size() > 1) {
            geometry->setPolygonRingStarts(source.polygonRingStarts_);
        }
        break;
    }
    geometry->setName(sourceName);
    copied->addGeometry(geometry);
    return copied;
}

model_ptr<GeometryCollection> FeatureLayerFilterRequest::SourceEvaluation::copyAttributeGeometry(
    AttributeCandidate const& candidate,
    Channel const& channel,
    uint32_t* transitionPivotIndex)
{
    if (transitionPivotIndex) {
        *transitionPivotIndex = AttributeValidityEntry::InvalidTransitionPivotIndex;
    }
    if (!candidate.hasValidity_ || !candidate.validity_) {
        return copyGeometryCollection(
            *resultLayer_,
            candidate.feature_->geomOrNull(),
            channel.definition_.geometryTypes_,
            channel.definition_.geometryName_);
    }

    std::string error;
    try {
        uint32_t computedTransitionPivotIndex = AttributeValidityEntry::InvalidTransitionPivotIndex;
        auto computed = candidate.validity_->computeGeometry(
            candidate.feature_->geomOrNull(),
            &error,
            &computedTransitionPivotIndex);
        if (!error.empty()) {
            issues_.add(channel.definition_.channelId_, "<geometry>", Scope::Attribute, error);
        }
        auto copied = copySelfContainedGeometry(
            *resultLayer_,
            computed,
            candidate.validity_->geometryName(),
            channel.definition_.geometryTypes_,
            channel.definition_.geometryName_);
        bool retainedTransitionLine = false;
        copied->forEachGeometry(
            [&](auto const& geometry)
            {
                retainedTransitionLine = geometry && geometry->geomType() == GeomType::Line;
                return !retainedTransitionLine;
            });
        if (transitionPivotIndex && retainedTransitionLine) {
            *transitionPivotIndex = computedTransitionPivotIndex;
        }
        return copied;
    }
    catch (std::exception const& exception) {
        issues_.add(
            channel.definition_.channelId_,
            "<geometry>",
            Scope::Attribute,
            fmt::format("Could not compute validity geometry: {}", exception.what()));
        return resultLayer_->newGeometryCollection(1, false);
    }
}

/** Copy one FeatureId into a destination subset model. */
static model_ptr<FeatureId>
copyFeatureId(PartitionSubsetLayer& target, model_ptr<FeatureId> const& source)
{
    return source ?
        target.newFeatureId(source->typeId(), source->keyValuePairs(), source->externalMapId()) :
        model_ptr<FeatureId>{};
}

model_ptr<FeatureId> FeatureLayerFilterRequest::SourceEvaluation::copyFeatureId(
    model_ptr<FeatureId> const& source,
    FeatureIdCache& cache)
{
    if (!source) {
        return {};
    }
    auto const key = std::make_pair(source->owningModel().get(), source->addr().value_);
    if (auto found = cache.find(key); found != cache.end()) {
        return found->second;
    }
    auto copied = mapget::copyFeatureId(*resultLayer_, source);
    cache.emplace(key, copied);
    return copied;
}

void FeatureLayerFilterRequest::SourceEvaluation::materializeChannel(
    Channel& channel,
    FeatureIdCache& featureIds)
{
    if (!channel.active_ || channel.filterCompilationFailed_) {
        return;
    }

    auto const quota = channel.definition_.pointCloudMaxPoints_.value_or(0);
    for (auto& candidate : channel.featureCandidates_) {
        auto values = candidate.featureValues_.materialize(
            *resultLayer_,
            channel.definition_.channelId_,
            channel.definition_.featureFields_,
            Scope::Feature,
            issues_);
        channel.output_->newFeatureEntry(
            copyFeatureId(candidate.feature_->id(), featureIds),
            channel.definition_.pointCloudMaxPoints_.value_or(0) ?
                copyPointCloudGeometry(
                    *resultLayer_,
                    candidate.feature_->geomOrNull(),
                    channel.definition_.geometryName_,
                    quota) :
                copyGeometryCollection(
                    *resultLayer_,
                    candidate.feature_->geomOrNull(),
                    channel.definition_.geometryTypes_,
                    channel.definition_.geometryName_),
            values,
            candidate.featureValues_.errors_);
    }

    for (auto& candidate : channel.attributeCandidates_) {
        auto hostValues = candidate.hostValues_.materialize(
            *resultLayer_,
            channel.definition_.channelId_,
            channel.definition_.featureFields_,
            Scope::Feature,
            issues_);
        auto entryValues = candidate.entryValues_.materialize(
            *resultLayer_,
            channel.definition_.channelId_,
            channel.definition_.entryFields_,
            Scope::Attribute,
            issues_);

        uint32_t transitionPivotIndex = AttributeValidityEntry::InvalidTransitionPivotIndex;
        auto geometry = copyAttributeGeometry(candidate, channel, &transitionPivotIndex);
        auto geometryDescriptionType = candidate.hasValidity_ && candidate.validity_ ?
            candidate.validity_->geometryDescriptionType() :
            ValidityData::NoGeometry;
        model_ptr<FeatureId> transitionFromFeatureId;
        model_ptr<FeatureId> transitionToFeatureId;
        auto transitionFromConnectedEnd = ValidityData::Start;
        auto transitionToConnectedEnd = ValidityData::Start;
        // Publish transition metadata only with a retained line and both endpoint
        // identities. Geometry selection may remove the transition line entirely.
        if (geometryDescriptionType == ValidityData::FeatureTransition) {
            if (transitionPivotIndex != AttributeValidityEntry::InvalidTransitionPivotIndex) {
                auto const from = candidate.validity_->transitionFromFeatureId();
                auto const to = candidate.validity_->transitionToFeatureId();
                auto const fromEnd = candidate.validity_->transitionFromConnectedEnd();
                auto const toEnd = candidate.validity_->transitionToConnectedEnd();
                if (from && to && fromEnd && toEnd) {
                    transitionFromFeatureId = copyFeatureId(from, featureIds);
                    transitionToFeatureId = copyFeatureId(to, featureIds);
                    transitionFromConnectedEnd = *fromEnd;
                    transitionToConnectedEnd = *toEnd;
                }
            }
            if (!transitionFromFeatureId || !transitionToFeatureId) {
                geometryDescriptionType = ValidityData::NoGeometry;
                transitionPivotIndex = AttributeValidityEntry::InvalidTransitionPivotIndex;
            }
        }
        channel.output_->newAttributeValidityEntry(
            copyFeatureId(candidate.feature_->id(), featureIds),
            geometry,
            candidate.attributeIndex_,
            candidate.hasValidity_,
            candidate.validityIndex_,
            candidate.validityCount_,
            hostValues,
            entryValues,
            candidate.attributeLayer_,
            candidate.attribute_->name(),
            geometryDescriptionType,
            transitionFromFeatureId,
            transitionFromConnectedEnd,
            transitionToFeatureId,
            transitionToConnectedEnd,
            transitionPivotIndex,
            candidate.hostValues_.errors_,
            candidate.entryValues_.errors_);
    }
}

/** Build a stable cross-tile identity for relation ordering and de-duplication. */
static std::string stableFeatureIdentity(model_ptr<Feature> const& feature)
{
    return fmt::format(
        "{}:{}",
        MapPartitionKey(feature->model()).toString(),
        feature->id()->toString());
}

model_ptr<GeometryCollection> FeatureLayerFilterRequest::copyRelationEffectiveGeometry(
    PartitionSubsetLayer& target,
    model_ptr<Feature> const& feature,
    model_ptr<MultiValidity> const& validities,
    FeatureLayerFilterChannel const& channel,
    std::string_view endpoint,
    Issues& issues,
    model_ptr<GeometryCollection> const& fallback)
{
    if (!validities || validities->size() == 0) {
        return fallback;
    }

    // Explicit validities replace the endpoint fallback, even if every validity
    // fails or the channel's geometry selector removes all computed geometry.
    auto result = target.newGeometryCollection(std::max<uint32_t>(1, validities->size()), false);
    for (uint32_t index = 0; index < validities->size(); ++index) {
        auto node = validities->at(index);
        if (!node) {
            continue;
        }
        auto owner = std::dynamic_pointer_cast<PartitionFeatureLayer const>(node->owningModel());
        auto validity = owner ? owner->resolve<Validity>(*node) : model_ptr<Validity>{};
        if (!validity) {
            continue;
        }
        try {
            std::string error;
            auto computed = validity->computeGeometry(feature->geomOrNull(), &error);
            if (!error.empty()) {
                issues.add(
                    channel.channelId_,
                    "<relation-geometry>",
                    Scope::Relation,
                    fmt::format("{} endpoint validity: {}", endpoint, error));
            }
            auto copied = copySelfContainedGeometry(
                target,
                computed,
                validity->geometryName(),
                channel.geometryTypes_,
                channel.geometryName_);
            copied->forEachGeometry(
                [&](model_ptr<Geometry> const& geometry)
                {
                    result->addGeometry(geometry);
                    return true;
                });
        }
        catch (std::exception const& exception) {
            issues.add(
                channel.channelId_,
                "<relation-geometry>",
                Scope::Relation,
                fmt::format(
                    "Could not compute {} endpoint validity geometry: {}",
                    endpoint,
                    exception.what()));
        }
    }
    return result;
}

/** Compare relation endpoints by the permanent south-west ownership rule. */
static bool southWestOwnerLess(
    MapPartitionKey const& left,
    std::string_view leftFeatureIdentity,
    MapPartitionKey const& right,
    std::string_view rightFeatureIdentity)
{
    // Object-local reciprocal relations use identity, never discovery-tile geography.
    if (left.partitionId_.kind() == PartitionKind::Object ||
        right.partitionId_.kind() == PartitionKind::Object)
        return std::tie(left.mapId_, left.layerId_, left.partitionId_, leftFeatureIdentity) <
            std::tie(right.mapId_, right.layerId_, right.partitionId_, rightFeatureIdentity);
    auto const [leftLongitude, leftLatitude] = left.partitionId_.tileId().southWestWgs84();
    auto const [rightLongitude, rightLatitude] = right.partitionId_.tileId().southWestWgs84();
    return std::make_tuple(
               leftLatitude,
               leftLongitude,
               left.partitionId_.tileId().level(),
               left.mapId_,
               left.layerId_,
               std::string(leftFeatureIdentity)) <
        std::make_tuple(
               rightLatitude,
               rightLongitude,
               right.partitionId_.tileId().level(),
               right.mapId_,
               right.layerId_,
               std::string(rightFeatureIdentity));
}

/** Return the first explicit root ordinal matching a completed relation endpoint. */
static std::optional<size_t> exactRootOrdinal(
    model_ptr<Feature> const& feature,
    PartitionSubsetLayer const& outputLayer,
    std::span<FeatureLayerFilterRoot const> exactRoots)
{
    if (!feature) {
        return std::nullopt;
    }
    auto const featureKey = MapPartitionKey(feature->model());
    if (featureKey.mapId_ != outputLayer.id().mapId_ ||
        featureKey.layerId_ != outputLayer.id().layerId_)
    {
        return std::nullopt;
    }
    auto const featureId = feature->id();
    if (!featureId) {
        return std::nullopt;
    }
    auto const featureIdParts = castToKeyValue(featureId->keyValuePairs());
    std::optional<size_t> firstOrdinal;
    for (auto const& root : exactRoots) {
        auto const identityMatches = !root.canonicalFeatureId_.empty() ?
            root.canonicalFeatureId_ == featureId->toString() :
            root.typeId_ == featureId->typeId() && root.featureId_ == featureIdParts;
        if (root.partitionId_ == featureKey.partitionId_ && identityMatches &&
            (!firstOrdinal || root.requestOrdinal_ < *firstOrdinal))
        {
            firstOrdinal = root.requestOrdinal_;
        }
    }
    return firstOrdinal;
}

tl::expected<FeatureLayerFilterSourceResult, simfil::Error> FeatureLayerFilterRequest::filterSource(
    PartitionFeatureLayer const& sourceLayer,
    bool materializeOutput,
    std::span<FeatureLayerFilterRoot const> exactRoots,
    FeatureLayerFilterCancellationCheck const& cancellationCheck,
    SimfilExpressionCache* expressionCache) const
{
    SimfilExpressionCache localCache;
    return SourceEvaluation::run(
        *this,
        sourceLayer,
        materializeOutput,
        exactRoots,
        cancellationCheck,
        expressionCache ? *expressionCache : localCache);
}

tl::expected<FeatureLayerFilterSourceResult, simfil::Error>
FeatureLayerFilterRequest::SourceEvaluation::run(
    FeatureLayerFilterRequest const& request,
    PartitionFeatureLayer const& sourceLayer,
    bool materializeOutput,
    std::span<FeatureLayerFilterRoot const> exactRoots,
    FeatureLayerFilterCancellationCheck const& cancellationCheck,
    SimfilExpressionCache& expressionCache)
{
    if (auto valid = request.validate(sourceLayer); !valid) {
        return tl::unexpected(valid.error());
    }
    if (sourceLayer.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InvalidArguments,
            "Source feature count exceeds the subset dependency representation.",
        });
    }

    SourceEvaluation evaluation(
        request,
        sourceLayer,
        materializeOutput,
        exactRoots,
        cancellationCheck,
        expressionCache);
    evaluation.prepare();

    // Error tiles keep their diagnostic and lifetime without evaluating a
    // partially converted model. They still need the requested channels:
    // relation completion checks their identity even with no matches, and a
    // point-group output can receive healthy members from neighboring tiles.
    if (sourceLayer.error()) {
        return evaluation.finish();
    }

    auto evaluator = ExpressionEvaluator::create(
        sourceLayer,
        request.bindings_,
        evaluation.traces_,
        expressionCache);
    if (!evaluator) {
        return tl::unexpected(evaluator.error());
    }
    evaluation.evaluator_ = std::move(*evaluator);

    // Cancellation stops scans at checkpoints and can leave collected candidates.
    // The service checks cancellation again before committing this partial result.
    evaluation.scanFeatures();
    evaluation.scanExactRoots();
    return evaluation.finish();
}

void FeatureLayerFilterRequest::SourceEvaluation::prepare()
{
    if (materializeOutput_) {
        resultLayer_ = std::make_shared<PartitionSubsetLayer>(
            sourceLayer_.partitionId(),
            sourceLayer_.stringPoolId(),
            sourceLayer_.mapId(),
            sourceLayer_.layerInfo(),
            sourceLayer_.strings(),
            request_.filterId_,
            request_.generation_);
        resultLayer_->setGeometryAnchor(sourceLayer_.geometryAnchor());
        resultLayer_->adoptSourceInfo(sourceLayer_);
        resultLayer_->setError(sourceLayer_.error());
        resultLayer_->setErrorCode(sourceLayer_.errorCode());
        resultLayer_->addDependency(TileSubsetDependency::fromSource(sourceLayer_));
        if (auto const& attachmentName = sourceLayer_.glbAttachmentName();
            attachmentName && !sourceLayer_.error())
        {
            resultLayer_->setGlbAttachmentName(*attachmentName);
        }
    }

    auto const activeChannels = request_.activeChannels();
    channels_.reserve(request_.channels_.size());
    for (auto const& requested : request_.channels_) {
        auto effective = requested;
        bool normalizationFailed = false;
        if (requested.rewrite_ || requested.scope_ == FeatureLayerFilterScope::Auto) {
            auto registry = sourceLayer_.layerSchema();
            if (registry) {
                auto normalized = registry->normalizeSearchQuery(
                    requested.entryFilter_.value_or("true"),
                    requestedScopeForNormalization(requested.scope_));
                if (!normalized) {
                    normalizationFailed = true;
                    issues_.add(
                        requested.channelId_,
                        requested.entryFilter_.value_or("true"),
                        requested.scope_ == FeatureLayerFilterScope::Attribute ?
                            Scope::Attribute :
                            Scope::Feature,
                        fmt::format(
                            "Search-query normalization failed: {}",
                            normalized.error().message));
                }
                else {
                    effective.entryFilter_ = std::move(normalized->normalizedQuery_);
                    effective.scope_ = concreteFilterScope(normalized->concreteScope_);
                }
            }
            else if (effective.scope_ == FeatureLayerFilterScope::Auto) {
                effective.scope_ = FeatureLayerFilterScope::Feature;
            }
        }

        auto scope = terminalScope(effective);
        model_ptr<TileSubsetChannel> output;
        if (resultLayer_) {
            output = resultLayer_->newChannel(
                effective.channelId_,
                scope,
                effective.geometryTypes_,
                effective.geometryName_ ?
                    std::optional<std::string_view>{*effective.geometryName_} :
                    std::nullopt,
                effective.featureFields_,
                effective.entryFields_);
        }
        channels_.push_back(Channel{
            std::move(effective),
            scope,
            output,
            std::set<std::string>(requested.featureTypes_.begin(), requested.featureTypes_.end()),
            normalizationFailed,
            activeChannels[channels_.size()],
        });
        auto& channel = channels_.back();
        if (channel.definition_.scope_ == FeatureLayerFilterScope::ShapePointAttribute)
            channel.sampleBindings_ =
                std::make_unique<SampleBindings>(channel.definition_.pointSeries_);
    }
}

void FeatureLayerFilterRequest::SourceEvaluation::scanFeatures()
{
    size_t sourceFeatureOrdinal = 0;
    for (auto const& feature : sourceLayer_) {
        if (cancellation_.boundary()) {
            break;
        }
        scanFeature(feature, sourceFeatureOrdinal++);
    }
}

void FeatureLayerFilterRequest::SourceEvaluation::scanFeature(
    model_ptr<Feature> const& feature,
    size_t sourceFeatureOrdinal)
{
    auto const featureSchema = feature->schemaType();
    simfil::ModelNode::Ptr featureContext;
    ExpressionEvaluator::ValueCache featureEvaluations;
    ShapePointRanges pointRanges;

    for (size_t channelIndex = 0; channelIndex < channels_.size(); ++channelIndex) {
        auto& channel = channels_[channelIndex];
        if (!channel.active_ || channel.filterCompilationFailed_ ||
            !featureTypeAllowed(feature, channel) ||
            channel.rejectsPointSchema(Scope::Feature, featureSchema))
        {
            continue;
        }
        if (!materializeOutput_ && !channel.definition_.group_) {
            continue;
        }
        if (channel.definition_.scope_ == FeatureLayerFilterScope::Relation && !exactRoots_.empty())
        {
            continue;
        }

        if (!featureContext) {
            featureContext = evaluator_->context(*feature);
        }
        auto hostMatch = evaluator_->filter(
            channel.definition_.featureFilter_,
            *featureContext,
            featureSchema,
            nullptr,
            &featureEvaluations);
        if (!hostMatch) {
            rejectFilterCandidate(
                channel,
                channel.definition_.featureFilter_,
                Scope::Feature,
                hostMatch.error(),
                featureSchema);
            continue;
        }
        if (!*hostMatch) {
            continue;
        }

        if (channel.definition_.group_) {
            collectPointGroupMembers(feature, channelIndex, channel);
            continue;
        }

        if (channel.definition_.scope_ == FeatureLayerFilterScope::Relation) {
            channel.relationRoots_.push_back(RelationRoot{
                feature,
                sourceFeatureOrdinal,
                false,
            });
            continue;
        }

        if (channel.definition_.scope_ == FeatureLayerFilterScope::Feature) {
            auto entryMatch = evaluator_->filter(
                channel.definition_.entryFilter_,
                *featureContext,
                featureSchema,
                collectEntryFilterDiagnostics_ ? &diagnostics_ : nullptr,
                &featureEvaluations);
            if (!entryMatch) {
                rejectFilterCandidate(
                    channel,
                    channel.definition_.entryFilter_,
                    Scope::Feature,
                    entryMatch.error());
                continue;
            }
            if (!*entryMatch) {
                continue;
            }
            channel.featureCandidates_.push_back(FeatureCandidate{
                feature,
                evaluator_->fields(
                    channel.definition_.channelId_,
                    *featureContext,
                    featureSchema,
                    channel.definition_.featureFields_,
                    Scope::Feature,
                    issues_,
                    &featureEvaluations),
            });
            continue;
        }

        if (channel.definition_.isShapePoint()) {
            scanShapePoints(
                feature,
                *featureContext,
                featureSchema,
                channel,
                featureEvaluations,
                pointRanges);
        }
        else {
            scanAttributes(feature, *featureContext, featureSchema, channel, featureEvaluations);
        }
    }
}

/** A single channel visiting one admitted source feature. Keep the host projection for
 * all its geometries; keep a geometry output record only if one of its rows passes. */
struct FeatureLayerFilterRequest::SourceEvaluation::PointScan
{
    SourceEvaluation& source;
    model_ptr<Feature> const& feature;
    simfil::ModelNode const& featureContext;
    simfil::SchemaType const& featureSchema;
    Channel& channel;
    ExpressionEvaluator::ValueCache& featureEvaluations;
    ShapePointRanges& ranges;
    FeatureLayerFilterChannel const& definition = channel.definition_;
    bool const bySample = definition.scope_ == FeatureLayerFilterScope::ShapePointAttribute;
    bool const needsContext = definition.entryFilter_.has_value() ||
        !definition.entryFields_.empty();
    std::optional<simfil::SchemaType> pointSchema;
    bool terminalOnly = false;
    std::optional<TileSubsetChannel::ShapePointHost> host;

    struct GeometryRows
    {
        model_ptr<Geometry> const& geometry;
        uint32_t ordinal;
        uint32_t count;
        std::optional<TileSubsetChannel::ShapePointGeometry> output;
    };

    // Do not compile a predicate for empty or excluded geometry. An engaged optional
    // with an empty SchemaType is the valid, schema-free path for a V7 source.
    bool prepareVertexPredicate()
    {
        if (bySample || pointSchema || !needsContext)
            return true;
        pointSchema = source.sourceLayer_.layerSchema()->shapePointQueryType(feature->typeId());
        if (!definition.entryFilter_)
            return true;
        if (channel.rejectsPointSchema(Scope::ShapePoint, *pointSchema))
            return false;
        auto terminal =
            source.evaluator_->selectsTerminalPoint(*definition.entryFilter_, *pointSchema);
        if (!terminal) {
            source.rejectFilterCandidate(
                channel,
                definition.entryFilter_,
                Scope::ShapePoint,
                terminal.error(),
                *pointSchema);
            return false;
        }
        terminalOnly = *terminal;
        return true;
    }

    bool visitGeometry(model_ptr<Geometry> const& geometry, uint32_t ordinal)
    {
        if (geometry->geomType() == GeomType::AABB ||
            geometry->geomType() == GeomType::GltfNodeIndex ||
            !geometrySelected(geometry, definition.geometryTypes_, definition.geometryName_))
            return true;
        if (ranges.size() <= ordinal)
            ranges.resize(ordinal + 1);
        auto& range = ranges[ordinal];
        if (!range)
            range = feature->shapePoints(ordinal, source.cancellation_.callback());
        auto count = range->size();
        if (!count)
            return true;
        if (!prepareVertexPredicate() || (terminalOnly && source.cancellation_.boundary()))
            return false;

        SampleBindings::Selection const* selected = nullptr;
        if (bySample) {
            auto schema = source.sourceLayer_.layerSchema();
            if (!schema)
                return true;
            selected =
                &channel.sampleBindings_
                     ->resolve(definition, *schema, feature->typeId(), *geometry, source.issues_);
            if (selected->empty())
                return true;
        }
        GeometryRows rows{geometry, ordinal, count, {}};
        // Always use original visible indices, even on a slice; never close or tessellate the line.
        for (uint32_t index = terminalOnly ? count - 1 : 0; index < count; ++index) {
            if (source.cancellation_.periodic())
                return false;
            auto point = range->at(index);
            if (!point || !visitPoint(rows, *point, selected))
                return false;
        }
        return true;
    }

    bool visitPoint(
        GeometryRows& geometry,
        ShapePointView const& point,
        SampleBindings::Selection const* selected)
    {
        if (!selected) {
            auto root = pointSchema ?
                source.evaluator_->context(*point.queryContext()) :
                simfil::ModelNode::Ptr{};
            return emit(geometry, point, root, pointSchema.value_or(simfil::SchemaType{}), {});
        }
        return point.forEachSample(
            [this, &geometry, &point](ShapePointView::Sample const& sample)
            {
                if (source.cancellation_.periodic())
                    return false;
                if (!sample.context_)
                    return emit(geometry, point, {}, {}, sample.locator_);
                auto root = source.evaluator_->context(*sample.context_);
                return emit(geometry, point, root, sample.context_->schemaType(), sample.locator_);
            },
            [selected](auto layer, auto name, auto field)
            {
                auto site = selected->find({layer, name});
                return site != selected->end() && site->second == field;
            },
            [this](auto layer, auto name, auto field, PointQueryError const& error)
            {
                source.issues_.add(
                    definition.channelId_,
                    fmt::format("{}/{}.{}", layer, name, field),
                    Scope::ShapePoint,
                    error.what());
            },
            needsContext);
    }

    TileSubsetChannel::ShapePointGeometry const& outputFor(GeometryRows& rows)
    {
        if (!host) {
            auto projection = source.evaluator_->fields(
                definition.channelId_,
                featureContext,
                featureSchema,
                definition.featureFields_,
                Scope::Feature,
                source.issues_,
                &featureEvaluations);
            auto slots = projection.materialize(
                *source.resultLayer_,
                definition.channelId_,
                definition.featureFields_,
                Scope::Feature,
                source.issues_);
            host = channel.output_->newShapePointHost(
                source.copyFeatureId(feature->id(), source.featureIds_),
                slots,
                projection.errors_);
        }
        if (!rows.output)
            rows.output = channel.output_->newShapePointGeometry(
                *host,
                rows.ordinal,
                rows.geometry->geomType(),
                rows.geometry->name());
        return *rows.output;
    }

    bool emit(
        GeometryRows& geometry,
        ShapePointView const& point,
        simfil::ModelNode::Ptr const& root,
        simfil::SchemaType const& schema,
        std::optional<ShapePointSampleLocator> const& locator)
    {
        if (bySample && channel.rejectsPointSchema(Scope::ShapePoint, schema))
            return true;
        ExpressionEvaluator::ValueCache pointEvaluations;
        if (definition.entryFilter_) {
            auto match = source.evaluator_->filter(
                definition.entryFilter_,
                *root,
                schema,
                source.collectEntryFilterDiagnostics_ ? &source.diagnostics_ : nullptr,
                &pointEvaluations,
                terminalOnly ? geometry.count : 1);
            if (!match) {
                auto const& error = match.error();
                source.rejectFilterCandidate(
                    channel,
                    definition.entryFilter_,
                    Scope::ShapePoint,
                    error,
                    schema,
                    terminalOnly && !error.compilation_ ? geometry.count : 1);
                // A failed vertex schema ends this geometry scan; sample bindings have independent
                // schemas.
                return bySample || !error.compilation_;
            }
            if (!*match)
                return true;
        }

        auto const& record = outputFor(geometry);
        if (definition.entryFields_.empty()) {
            channel.output_
                ->newShapePointEntry(record, point.pointIndex(), point.position(), {}, {}, locator);
            return true;
        }
        auto projection = source.evaluator_->fields(
            definition.channelId_,
            *root,
            schema,
            definition.entryFields_,
            Scope::ShapePoint,
            source.issues_,
            &pointEvaluations);
        auto slots = projection.materialize(
            *source.resultLayer_,
            definition.channelId_,
            definition.entryFields_,
            Scope::ShapePoint,
            source.issues_);
        channel.output_->newShapePointEntry(
            record,
            point.pointIndex(),
            point.position(),
            slots,
            projection.errors_,
            locator);
        return true;
    }
};

void FeatureLayerFilterRequest::SourceEvaluation::scanShapePoints(
    model_ptr<Feature> const& feature,
    simfil::ModelNode const& featureContext,
    simfil::SchemaType const& featureSchema,
    Channel& channel,
    ExpressionEvaluator::ValueCache& featureEvaluations,
    ShapePointRanges& ranges)
{
    if (auto geometries = feature->geomOrNull()) {
        PointScan scan{
            *this,
            feature,
            featureContext,
            featureSchema,
            channel,
            featureEvaluations,
            ranges};
        uint32_t ordinal = 0;
        geometries->forEachGeometry([&scan, &ordinal](model_ptr<Geometry> const& geometry)
                                    { return scan.visitGeometry(geometry, ordinal++); });
    }
}

struct FeatureLayerFilterRequest::SourceEvaluation::AttributeScan
{
    SourceEvaluation& source;
    model_ptr<Feature> const& feature;
    simfil::ModelNode const& featureContext;
    simfil::SchemaType const& featureSchema;
    Channel& channel;
    ExpressionEvaluator::ValueCache& featureEvaluations;
    std::optional<ExpressionEvaluator::Projection> hostValues;
    uint32_t nextIndex = 0;

    struct Site
    {
        std::string_view layer;
        model_ptr<Attribute> const& attribute;
        uint32_t index;
        AttributeValidityView validities;
        simfil::SchemaType schema;
    };

    void
    issue(std::string_view layer, Attribute const& attribute, PointQueryError const& error) const
    {
        source.issues_.add(
            channel.definition_.channelId_,
            "<validity>",
            Scope::Attribute,
            fmt::format("{}.{}: {}", layer, attribute.name(), error.what()));
    }

    void evaluate(
        Site const& site,
        model_ptr<Validity> const& validity,
        bool hasValidity,
        uint32_t validityIndex,
        uint32_t validityCount)
    {
        if (channel.filterCompilationFailed_) {
            return;
        }
        auto context = site.validities.queryContext(site.index, validityIndex);
        source.evaluator_->addBindings(context);
        ExpressionEvaluator::ValueCache attributeEvaluations;
        auto entryMatch = source.evaluator_->filter(
            channel.definition_.entryFilter_,
            *context,
            site.schema,
            source.collectEntryFilterDiagnostics_ ? &source.diagnostics_ : nullptr,
            &attributeEvaluations);
        if (!entryMatch) {
            source.rejectFilterCandidate(
                channel,
                channel.definition_.entryFilter_,
                Scope::Attribute,
                entryMatch.error());
            return;
        }
        if (!*entryMatch) {
            return;
        }
        if (!hostValues) {
            hostValues = source.evaluator_->fields(
                channel.definition_.channelId_,
                featureContext,
                featureSchema,
                channel.definition_.featureFields_,
                Scope::Feature,
                source.issues_,
                &featureEvaluations);
        }
        channel.attributeCandidates_.push_back(AttributeCandidate{
            feature,
            site.attribute,
            validity,
            std::string(site.layer),
            site.index,
            hasValidity,
            validityIndex,
            validityCount,
            *hostValues,
            source.evaluator_->fields(
                channel.definition_.channelId_,
                *context,
                site.schema,
                channel.definition_.entryFields_,
                Scope::Attribute,
                source.issues_,
                &attributeEvaluations),
        });
    }

    void visit(Site const& site)
    {
        auto count = site.validities.size();
        if (!count) {
            // An occurrence without validities still produces one host-geometry candidate.
            evaluate(site, {}, false, 0, 1);
            return;
        }
        for (uint32_t index = 0; index < count; ++index) {
            if (source.cancellation_.periodic())
                break;
            // Keep the original public slot: even coincident markers can refer to distinct records.
            try {
                if (auto validity = site.validities.at(index))
                    evaluate(site, validity, true, index, count);
            }
            catch (PointQueryError const& error) {
                issue(site.layer, *site.attribute, error);
            }
        }
    }

    bool attribute(std::string_view layer, model_ptr<Attribute> const& attr)
    {
        if (source.cancellation_.periodic())
            return false;
        auto index = nextIndex++;
        try {
            auto validities = attr->validityView(feature, layer);
            auto const payload = attr->schemaType();
            auto const registry = source.sourceLayer_.layerSchema();
            auto id = registry ?
                registry->attributeQuerySchema(feature->typeId(), payload.id()) :
                simfil::NoTypeId;
            visit(
                {layer,
                 attr,
                 index,
                 std::move(validities),
                 id ? registry->mapSchema()->schemaType(id) : payload});
            return !channel.filterCompilationFailed_;
        }
        catch (PointQueryError const& error) {
            issue(layer, *attr, error);
            return true;  // An invalid layout must not hide another occurrence.
        }
    }
};

void FeatureLayerFilterRequest::SourceEvaluation::scanAttributes(
    model_ptr<Feature> const& feature,
    simfil::ModelNode const& featureContext,
    simfil::SchemaType const& featureSchema,
    Channel& channel,
    ExpressionEvaluator::ValueCache& featureEvaluations)
{
    if (auto layers = feature->attributeLayersOrNull()) {
        AttributeScan
            scan{*this, feature, featureContext, featureSchema, channel, featureEvaluations, {}};
        layers->forEachLayer(
            [&scan](std::string_view layer, model_ptr<AttributeLayer> const& attributes)
            {
                return attributes->forEachAttribute(
                    [&scan, layer](auto const& attr) { return scan.attribute(layer, attr); });
            });
    }
}

void FeatureLayerFilterRequest::SourceEvaluation::scanExactRoots()
{
    if (!materializeOutput_ || exactRoots_.empty()) {
        return;
    }

    for (auto const& root : exactRoots_) {
        if (cancellation_.periodic()) {
            break;
        }
        if (root.partitionId_ != sourceLayer_.partitionId()) {
            continue;
        }
        auto feature = root.canonicalFeatureId_.empty() ?
            sourceLayer_.find(root.typeId_, root.featureId_) :
            sourceLayer_.find(root.canonicalFeatureId_);
        for (auto& channel : channels_) {
            if (channel.definition_.scope_ != FeatureLayerFilterScope::Relation) {
                continue;
            }
            if (!feature) {
                issues_.add(
                    channel.definition_.channelId_,
                    "<exact-root>",
                    Scope::Relation,
                    fmt::format(
                        "Exact relation root '{}' was not found in tile {}.",
                        root.canonicalFeatureId_.empty() ? root.typeId_ : root.canonicalFeatureId_,
                        sourceLayer_.partitionId().toString()));
                continue;
            }
            if (!channel.active_ || !featureTypeAllowed(feature, channel)) {
                continue;
            }
            auto context = evaluator_->context(*feature);
            auto rootMatch = evaluator_->filter(
                channel.definition_.featureFilter_,
                *context,
                feature->schemaType());
            if (!rootMatch) {
                rejectFilterCandidate(
                    channel,
                    channel.definition_.featureFilter_,
                    Scope::Feature,
                    rootMatch.error());
                continue;
            }
            if (*rootMatch) {
                channel.relationRoots_.push_back(RelationRoot{
                    feature,
                    root.requestOrdinal_,
                    true,
                });
            }
        }
    }
}

FeatureLayerFilterSourceResult FeatureLayerFilterRequest::SourceEvaluation::finish()
{
    std::vector<FeatureLayerPointGroupMember> pointGroupMembers;
    std::vector<FeatureLayerRelationDescriptor> relationDescriptors;
    for (size_t channelIndex = 0; channelIndex < channels_.size(); ++channelIndex) {
        auto& channel = channels_[channelIndex];
        if (materializeOutput_ && channel.definition_.scope_ == FeatureLayerFilterScope::Relation) {
            collectStoredRelationDescriptors(channelIndex, channel);
        }
        if (resultLayer_) {
            materializeChannel(channel, featureIds_);
        }
        pointGroupMembers.insert(
            pointGroupMembers.end(),
            std::make_move_iterator(channel.pointGroupMembers_.begin()),
            std::make_move_iterator(channel.pointGroupMembers_.end()));
        relationDescriptors.insert(
            relationDescriptors.end(),
            std::make_move_iterator(channel.relationDescriptors_.begin()),
            std::make_move_iterator(channel.relationDescriptors_.end()));
    }
    return FeatureLayerFilterSourceResult{
        std::move(resultLayer_),
        std::move(pointGroupMembers),
        std::move(relationDescriptors),
        issues_.values(),
        std::move(traces_),
        std::move(diagnostics_),
        static_cast<uint32_t>(sourceLayer_.size()),
    };
}

bool FeatureLayerFilterRequest::SourceEvaluation::featureTypeAllowed(
    model_ptr<Feature> const& feature,
    Channel const& channel)
{
    return channel.featureTypes_.empty() ||
        channel.featureTypes_.contains(std::string(feature->typeId()));
}

tl::expected<FeatureLayerPointGroupCompletion, simfil::Error>
FeatureLayerFilterRequest::completePointGroups(
    PartitionSubsetLayer& outputLayer,
    std::span<FeatureLayerPointGroupMember const> members,
    FeatureLayerFilterCancellationCheck const& cancellationCheck,
    SimfilExpressionCache* expressionCache) const
{
    SimfilExpressionCache localCache;
    auto& compileCache = expressionCache ? *expressionCache : localCache;
    using GroupId = std::pair<size_t, FeatureLayerPointGroupKey>;
    std::map<GroupId, std::vector<FeatureLayerPointGroupMember>> groups;
    CancellationProbe cancellation(cancellationCheck);
    for (auto const& member : members) {
        if (cancellation.periodic()) {
            return FeatureLayerPointGroupCompletion{
                {},
                {},
                0,
            };
        }
        if (member.channelIndex_ >= channels_.size() || !channels_[member.channelIndex_].group_) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InternalError,
                "Point-group contribution references a non-group channel.",
            });
        }
        groups[{member.channelIndex_, member.key_}].push_back(member);
    }

    Issues issues;
    std::map<std::string, simfil::Trace> traces;
    // All source tiles in one filter namespace use compatible StringIds and
    // one layer schema. Reuse the schema-installed evaluator across halo
    // tiles as well as across groups; keying by model address would still
    // rebuild it up to nine times for every output tile.
    std::map<std::string, std::unique_ptr<ExpressionEvaluator>> evaluatorsByStringPool;
    size_t entriesAdded = 0;
    auto stableFeatureIdentity = [](model_ptr<Feature> const& feature)
    {
        return fmt::format("{}:{}", feature->model().mapId(), feature->id()->toString());
    };

    // Each completed group is appended immediately. Cancellation returns the
    // current count; the service discards the output rather than rolling it back.
    for (auto& [groupId, groupMembers] : groups) {
        if (cancellation.boundary()) {
            return FeatureLayerPointGroupCompletion{
                issues.values(),
                std::move(traces),
                entriesAdded,
            };
        }
        auto const channelIndex = groupId.first;
        auto const& key = groupId.second;
        auto const& definition = channels_[channelIndex];
        if (groupMembers.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                fmt::format(
                    "Point-grid channel '{}' produced too many members in one cell.",
                    definition.channelId_),
            });
        }

        std::ranges::sort(
            groupMembers,
            [&](auto const& left, auto const& right)
            {
                auto leftIdentity = stableFeatureIdentity(left.feature_);
                auto rightIdentity = stableFeatureIdentity(right.feature_);
                return std::tie(leftIdentity, left.geometryOrdinal_, left.pointOrdinal_) <
                    std::tie(rightIdentity, right.geometryOrdinal_, right.pointOrdinal_);
            });

        auto const& representative = groupMembers.front();
        auto const& representativeLayer = representative.feature_->model();
        auto const evaluatorKey = representativeLayer.stringPoolId();
        auto evaluator = evaluatorsByStringPool.find(evaluatorKey);
        if (evaluator == evaluatorsByStringPool.end()) {
            auto created =
                ExpressionEvaluator::create(representativeLayer, bindings_, traces, compileCache);
            if (!created) {
                return tl::unexpected(created.error());
            }
            evaluator = evaluatorsByStringPool.emplace(evaluatorKey, std::move(*created)).first;
        }

        std::vector<model_ptr<Feature>> features;
        features.reserve(groupMembers.size());
        for (auto const& member : groupMembers) {
            features.push_back(member.feature_);
        }
        auto featureArray = simfil::model_ptr<FeatureArrayView>::make(features);
        auto context = simfil::model_ptr<simfil::OverlayNode>::make(
            simfil::Value::field(*representative.feature_));
        evaluator->second->addBindings(context);
        context->set(StringPool::OverlayFeaturesStr, simfil::Value::field(featureArray));

        auto outputChannel = outputLayer.at(channelIndex);
        if (!outputChannel || outputChannel->scope() != Scope::Group ||
            outputChannel->channelId() != definition.channelId_)
        {
            return tl::unexpected(simfil::Error{
                simfil::Error::InternalError,
                "Point-group output channel does not match its request definition.",
            });
        }
        auto const representativeSchema =
            representative.feature_->schemaType();
        auto values = evaluator->second->fields(
            definition.channelId_,
            *context,
            representativeSchema,
            definition.entryFields_,
            Scope::Group,
            issues);
        auto groupKey = outputLayer.newArray(3, true);
        groupKey->append(key.x_);
        groupKey->append(key.y_);
        groupKey->append(key.z_);

        auto geometry = outputLayer.newGeometryCollection(1, true);
        auto pointGeometry = outputLayer.newGeometry(GeomType::Points, 1, true);
        pointGeometry->append(representative.representativePoint_);
        pointGeometry->setName(
            representative.geometryName_ ?
                std::optional<std::string_view>{*representative.geometryName_} :
                std::nullopt);
        geometry->addGeometry(pointGeometry);

        auto representativeId = copyFeatureId(outputLayer, representative.feature_->id());
        std::vector<model_ptr<FeatureId>> memberIds;
        memberIds.reserve(groupMembers.size());
        for (size_t memberIndex = 0; memberIndex < groupMembers.size(); ++memberIndex) {
            // The representative is also the first group member. Reuse its
            // model node instead of serializing the same FeatureId twice for
            // every group (especially costly for singleton point groups).
            memberIds.push_back(
                memberIndex == 0 ?
                    representativeId :
                    copyFeatureId(outputLayer, groupMembers[memberIndex].feature_->id()));
        }
        auto materialized = values.materialize(
            outputLayer,
            definition.channelId_,
            definition.entryFields_,
            Scope::Group,
            issues);
        outputChannel->newGroupEntry(
            groupKey,
            representativeId,
            geometry,
            materialized,
            memberIds,
            values.errors_);
        ++entriesAdded;
    }

    return FeatureLayerPointGroupCompletion{
        issues.values(),
        std::move(traces),
        entriesAdded,
    };
}

tl::expected<FeatureLayerRelationCompletion, simfil::Error>
FeatureLayerFilterRequest::completeRelations(
    PartitionSubsetLayer& outputLayer,
    std::span<FeatureLayerRelationDescriptor const> descriptors,
    std::span<MapPartitionKey const> requestedOutputKeys,
    std::span<FeatureLayerFilterRoot const> exactRoots,
    FeatureLayerFilterCancellationCheck const& cancellationCheck,
    SimfilExpressionCache* expressionCache) const
{
    SimfilExpressionCache localCache;
    auto& compileCache = expressionCache ? *expressionCache : localCache;
    Issues issues;
    std::map<std::string, simfil::Trace> traces;
    size_t entriesAdded = 0;
    size_t skippedOwnerOutsideCoverage = 0;
    CancellationProbe cancellation(cancellationCheck);

    // Compilation and bindings belong to the source model, not to an individual
    // edge. Retain the evaluator while its descriptors keep that model alive.
    std::map<PartitionFeatureLayer const*, std::unique_ptr<ExpressionEvaluator>> evaluators;
    auto evaluatorFor = [&](PartitionFeatureLayer const& model)
        -> tl::expected<ExpressionEvaluator*, simfil::Error>
    {
        auto& evaluator = evaluators[&model];
        if (!evaluator) {
            auto created = ExpressionEvaluator::create(model, bindings_, traces, compileCache);
            if (!created)
                return tl::unexpected(created.error());
            evaluator = std::move(*created);
        }
        return evaluator.get();
    };

    for (size_t channelIndex = 0; channelIndex < channels_.size(); ++channelIndex) {
        if (cancellation.boundary()) {
            return FeatureLayerRelationCompletion{
                issues.values(),
                std::move(traces),
                entriesAdded,
                skippedOwnerOutsideCoverage,
            };
        }
        auto const& definition = channels_[channelIndex];
        if (definition.scope_ != FeatureLayerFilterScope::Relation) {
            continue;
        }
        if (!definition.relation_) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InternalError,
                "Relation completion received a channel without relation options.",
            });
        }
        auto outputChannel = outputLayer.at(channelIndex);
        if (!outputChannel || outputChannel->scope() != Scope::Relation ||
            outputChannel->channelId() != definition.channelId_)
        {
            return tl::unexpected(simfil::Error{
                simfil::Error::InternalError,
                "Relation output channel does not match its request definition.",
            });
        }

        std::optional<std::regex> namePattern;
        if (definition.relation_->relationNamePattern_) {
            try {
                namePattern
                    .emplace(*definition.relation_->relationNamePattern_, std::regex::ECMAScript);
            }
            catch (std::regex_error const& error) {
                issues.add(
                    definition.channelId_,
                    *definition.relation_->relationNamePattern_,
                    Scope::Relation,
                    fmt::format(
                        "Relation-name regular expression compilation failed: {}",
                        error.what()));
                continue;
            }
        }
        auto relationNameAccepted = [&](model_ptr<Relation> const& relation)
        {
            return relation &&
                (!namePattern ||
                 std::regex_match(relation->name().begin(), relation->name().end(), *namePattern));
        };

        struct DirectedRelation
        {
            FeatureLayerRelationDescriptor const* descriptor_;
            std::string source_;
            std::string target_;
            std::string id_;
        };
        std::vector<DirectedRelation> directed;
        for (auto const& descriptor : descriptors) {
            if (cancellation.periodic()) {
                return FeatureLayerRelationCompletion{
                    issues.values(),
                    std::move(traces),
                    entriesAdded,
                    skippedOwnerOutsideCoverage,
                };
            }
            if (descriptor.channelIndex_ == channelIndex && descriptor.source_ &&
                descriptor.relation_ && descriptor.target_)
            {
                auto source = stableFeatureIdentity(descriptor.source_);
                auto id = fmt::format("{}#{}", source, descriptor.relationOrdinal_);
                directed.push_back({
                    &descriptor,
                    std::move(source),
                    stableFeatureIdentity(descriptor.target_),
                    std::move(id),
                });
            }
        }
        std::ranges::sort(directed, {}, &DirectedRelation::id_);

        // Borrow keys from the now stable, sorted vector. Popping from the back
        // pairs parallel edges in exactly the same lexical order as emission.
        using Endpoints = std::pair<std::string_view, std::string_view>;
        std::map<Endpoints, std::vector<std::string const*>> byEndpoints;
        if (definition.relation_->mergeTwoway_) {
            for (auto const& edge : directed | std::views::reverse) {
                if (cancellation.periodic())
                    return FeatureLayerRelationCompletion{
                        issues.values(), std::move(traces), entriesAdded, skippedOwnerOutsideCoverage};
                byEndpoints[{edge.source_, edge.target_}].push_back(&edge.id_);
            }
        }

        using Emission = std::tuple<std::string, DirectedRelation const*, bool>;
        std::vector<Emission> emissions;
        std::set<std::string> consumedRelations;

        for (auto const& edge : directed) {
            if (cancellation.periodic()) {
                return FeatureLayerRelationCompletion{
                    issues.values(),
                    std::move(traces),
                    entriesAdded,
                    skippedOwnerOutsideCoverage,
                };
            }
            auto const* descriptor = edge.descriptor_;
            if (!consumedRelations.insert(edge.id_).second) {
                continue;
            }

            bool twoway = false;
            std::string reverseId;
            if (definition.relation_->mergeTwoway_) {
                auto opposite = byEndpoints.find({edge.target_, edge.source_});
                if (opposite != byEndpoints.end()) {
                    auto& candidates = opposite->second;
                    while (!candidates.empty()) {
                        auto const& candidateId = *candidates.back();
                        candidates.pop_back();
                        if (consumedRelations.insert(candidateId).second) {
                            reverseId = candidateId;
                            twoway = true;
                            break;
                        }
                    }
                }

                // A target outside the channel's roots can still own the reverse edge.
                if (!twoway) {
                    for (uint32_t ordinal = 0; ordinal < descriptor->target_->numRelations();
                         ++ordinal) {
                        auto reverse = descriptor->target_->getRelation(ordinal);
                        if (!relationNameAccepted(reverse)) {
                            continue;
                        }
                        auto reverseTarget = reverse->target();
                        if (!reverseTarget ||
                            reverseTarget->mapId() != descriptor->source_->model().mapId() ||
                            reverseTarget->externalMapId() ||
                            reverseTarget->toString() != descriptor->source_->id()->toString())
                        {
                            continue;
                        }
                        auto candidateId = fmt::format("{}#{}", edge.target_, ordinal);
                        if (!consumedRelations.insert(candidateId).second) {
                            continue;
                        }
                        reverseId = std::move(candidateId);
                        twoway = true;
                        break;
                    }
                }
            }

            auto relationId = edge.id_;
            if (twoway) {
                if (reverseId < relationId) {
                    relationId = fmt::format("{}<->{}", reverseId, relationId);
                }
                else {
                    relationId = fmt::format("{}<->{}", relationId, reverseId);
                }
            }

            if (twoway && exactRoots.empty()) {
                // Ownership is permanent: omit the pair if its owner lies outside
                // requested coverage, instead of moving it to the visible endpoint.
                auto const sourceKey = MapPartitionKey(descriptor->source_->model());
                auto const targetKey = descriptor->targetTileKey_.value_or(
                    MapPartitionKey(descriptor->target_->model()));
                auto const sourceFeatureIdentity = descriptor->source_->id()->toString();
                auto const targetFeatureIdentity = descriptor->target_->id()->toString();
                auto const& owner =
                    southWestOwnerLess(
                        sourceKey,
                        sourceFeatureIdentity,
                        targetKey,
                        targetFeatureIdentity) ?
                    sourceKey :
                    targetKey;
                auto const ownerRequested = std::ranges::find(requestedOutputKeys, owner) !=
                    requestedOutputKeys.end();
                if (!ownerRequested) {
                    ++skippedOwnerOutsideCoverage;
                    continue;
                }
                if (owner != outputLayer.id()) {
                    continue;
                }
            }
            else if (twoway) {
                // Exact-root requests follow the first explicit root's output;
                // reciprocal discovery from a later root must not duplicate it.
                auto ownerRootOrdinal = descriptor->rootOrdinal_;
                if (auto sourceRoot =
                        exactRootOrdinal(descriptor->source_, outputLayer, exactRoots)) {
                    ownerRootOrdinal = std::min(ownerRootOrdinal, *sourceRoot);
                }
                if (auto targetRoot =
                        exactRootOrdinal(descriptor->target_, outputLayer, exactRoots)) {
                    ownerRootOrdinal = std::min(ownerRootOrdinal, *targetRoot);
                }
                if (descriptor->rootOrdinal_ != ownerRootOrdinal) {
                    continue;
                }
            }

            emissions.emplace_back(std::move(relationId), &edge, twoway);
        }

        std::ranges::sort(
            emissions,
            {},
            [](Emission const& emission) -> std::string const& { return std::get<0>(emission); });

        // Project and copy each endpoint once per channel, even when several
        // emitted relations share it. Every entry belongs to the output model.
        std::map<std::string, model_ptr<FeatureEntry>> endpointEntries;
        auto endpointEntry = [&](model_ptr<Feature> const& feature, std::string const& identity)
            -> tl::expected<model_ptr<FeatureEntry>, simfil::Error>
        {
            if (auto found = endpointEntries.find(identity); found != endpointEntries.end()) {
                return found->second;
            }

            auto evaluator = evaluatorFor(feature->model());
            if (!evaluator) {
                return tl::unexpected(evaluator.error());
            }
            auto context = (*evaluator)->context(*feature);
            auto values =
                (*evaluator)
                    ->fields(
                        definition.channelId_,
                        *context,
                        feature->schemaType(),
                        definition.featureFields_,
                        Scope::Feature,
                        issues);
            bool downgradedGltfNodeIndex = false;
            auto materialized = values.materialize(
                outputLayer,
                definition.channelId_,
                definition.featureFields_,
                Scope::Feature,
                issues);
            auto entry = outputChannel->newFeatureEntry(
                copyFeatureId(outputLayer, feature->id()),
                copyGeometryCollection(
                    outputLayer,
                    feature->geomOrNull(),
                    definition.geometryTypes_,
                    definition.geometryName_,
                    MapPartitionKey(feature->model()) == outputLayer.id(),
                    &downgradedGltfNodeIndex),
                materialized,
                values.errors_);
            if (downgradedGltfNodeIndex) {
                issues.add(
                    definition.channelId_,
                    "<relation-geometry>",
                    Scope::Relation,
                    "Foreign GLTF node geometry was downgraded to its AABB because tile "
                    "attachments are tile-local.");
            }
            endpointEntries.emplace(identity, entry);
            return entry;
        };

        for (auto const& [relationId, edge, twoway] : emissions) {
            if (cancellation.periodic()) {
                return FeatureLayerRelationCompletion{
                    issues.values(),
                    std::move(traces),
                    entriesAdded,
                    skippedOwnerOutsideCoverage,
                };
            }
            auto const& descriptor = *edge->descriptor_;
            auto evaluator = evaluatorFor(descriptor.source_->model());
            if (!evaluator) {
                return tl::unexpected(evaluator.error());
            }
            auto context = (*evaluator)->relationContext(descriptor, twoway);
            auto const relationSchema =
                descriptor.relation_->schemaType();
            if (!descriptor.entryFilterPreflighted_) {
                auto entryMatch =
                    (*evaluator)->filter(definition.entryFilter_, *context, relationSchema);
                if (!entryMatch) {
                    issues.add(
                        definition.channelId_,
                        definition.entryFilter_.value_or("true"),
                        Scope::Relation,
                        fmt::format(
                            "{} failure: {}",
                            entryMatch.error().compilation_ ?
                                "Filter compilation" :
                                "Filter evaluation",
                            entryMatch.error().error_.message));
                    continue;
                }
                if (!*entryMatch) {
                    continue;
                }
            }

            auto sourceEntry = endpointEntry(descriptor.source_, edge->source_);
            if (!sourceEntry) {
                return tl::unexpected(sourceEntry.error());
            }
            auto targetEntry = endpointEntry(descriptor.target_, edge->target_);
            if (!targetEntry) {
                return tl::unexpected(targetEntry.error());
            }
            auto relationValues =
                (*evaluator)
                    ->fields(
                        definition.channelId_,
                        *context,
                        relationSchema,
                        definition.entryFields_,
                        Scope::Relation,
                        issues);
            auto sourceGeometry = copyRelationEffectiveGeometry(
                outputLayer,
                descriptor.source_,
                descriptor.relation_->sourceValidityOrNull(),
                definition,
                "source",
                issues,
                (*sourceEntry)->geometry());
            auto targetGeometry = copyRelationEffectiveGeometry(
                outputLayer,
                descriptor.target_,
                descriptor.relation_->targetValidityOrNull(),
                definition,
                "target",
                issues,
                (*targetEntry)->geometry());
            auto sourceData = descriptor.relation_->sourceDataReferences();
            auto materialized = relationValues.materialize(
                outputLayer,
                definition.channelId_,
                definition.entryFields_,
                Scope::Relation,
                issues);
            outputChannel->newRelationEntry(
                relationId,
                descriptor.relation_->name(),
                sourceData ? sourceData->toJson().dump() : std::string{},
                RelationDirection::Forward,
                twoway,
                *sourceEntry,
                *targetEntry,
                sourceGeometry,
                targetGeometry,
                materialized,
                relationValues.errors_);
            ++entriesAdded;
        }
    }

    return FeatureLayerRelationCompletion{
        issues.values(),
        std::move(traces),
        entriesAdded,
        skippedOwnerOutsideCoverage,
    };
}

tl::expected<PartitionSubsetLayer::Ptr, simfil::Error>
FeatureLayerFilterRequest::filter(PartitionFeatureLayer const& sourceLayer) const
{
    if (std::ranges::any_of(
            channels_,
            [](auto const& channel) {
                return channel.group_.has_value() ||
                    channel.scope_ == FeatureLayerFilterScope::Relation;
            }))
    {
        return tl::unexpected(simfil::Error{
            simfil::Error::Unimplemented,
            "FeatureLayerFilterRequest::filter() is source-local; point groups and stored "
            "relations require the service executor.",
        });
    }

    auto sourceResult = filterSource(sourceLayer, true);
    if (!sourceResult) {
        return tl::unexpected(sourceResult.error());
    }
    for (auto const& issue : sourceResult->issues_) {
        sourceResult->layer_->addIssue(issue);
    }
    sourceResult->layer_->setTraces(std::move(sourceResult->traces_));
    sourceResult->layer_->setDiagnostics(sourceResult->diagnostics_);
    return std::move(sourceResult->layer_);
}

tl::expected<std::vector<model_ptr<Feature>>, simfil::Error> PartitionFeatureLayer::find(
    FeatureLayerSelector const& selector,
    std::function<bool()> const& cancellationCheck) const
{
    auto selected = find(std::span<FeatureLayerSelector const>{&selector, 1}, cancellationCheck);
    if (!selected) {
        return tl::unexpected(selected.error());
    }
    return std::move(selected->front());
}

tl::expected<std::vector<std::vector<model_ptr<Feature>>>, simfil::Error>
PartitionFeatureLayer::find(
    std::span<FeatureLayerSelector const> selectors,
    std::function<bool()> const& cancellationCheck,
    SimfilExpressionCache* expressionCache) const
{
    SimfilExpressionCache localCache;
    auto& compileCache = expressionCache ? *expressionCache : localCache;
    std::vector<std::vector<model_ptr<Feature>>> results(selectors.size());
    auto const cancelled = [&]()
    {
        return cancellationCheck && cancellationCheck();
    };
    if (selectors.empty() || cancelled()) {
        return results;
    }

    bool needsEvaluator = false;
    for (size_t index = 0; index < selectors.size(); ++index) {
        if (cancelled()) {
            return std::vector<std::vector<model_ptr<Feature>>>(selectors.size());
        }
        auto const& selector = selectors[index];
        if (selector.canonicalFeatureId_) {
            if (!selector.typeId_.empty() || selector.featureFilter_ ||
                selector.featureIdExpression_ || !selector.bindings_.empty())
            {
                return tl::unexpected(simfil::Error{
                    simfil::Error::InvalidArguments,
                    "An exact feature selector cannot also contain a type, filter, "
                    "feature-ID expression, or bindings.",
                });
            }
            if (auto feature = find(*selector.canonicalFeatureId_)) {
                results[index].push_back(std::move(feature));
            }
            continue;
        }

        auto const hasFilter = selector.featureFilter_ && !selector.featureFilter_->empty();
        auto const hasIdExpression = selector.featureIdExpression_ &&
            !selector.featureIdExpression_->empty();
        if (selector.typeId_.empty() || hasFilter == hasIdExpression) {
            return tl::unexpected(simfil::Error{
                simfil::Error::InvalidArguments,
                "A feature selector requires a type and exactly one filter or feature-ID "
                "expression.",
            });
        }
        needsEvaluator = true;
    }
    if (!needsEvaluator) {
        return results;
    }

    auto sourceStrings = std::dynamic_pointer_cast<StringPool>(strings());
    if (!sourceStrings) {
        return tl::unexpected(simfil::Error{
            simfil::Error::InternalError,
            fmt::format("Feature layer '{}' does not use a mapget StringPool.", stringPoolId()),
        });
    }
    auto evaluatorStrings = std::make_shared<StringPool>(*sourceStrings);
    auto environment = makeEnvironment(evaluatorStrings);
    environment->setSchema(layerSchema()->rootType());

    std::vector<model_ptr<Feature>> allFeatures;
    allFeatures.reserve(size());
    std::unordered_map<std::string_view, model_ptr<Feature>> representativeByType;
    for (auto const& feature : *this) {
        if (cancelled()) {
            return results;
        }
        allFeatures.push_back(feature);
        representativeByType.try_emplace(feature->typeId(), feature);
    }
    auto featureArray = simfil::model_ptr<FeatureArrayView>::make(std::move(allFeatures));
    auto const& features = featureArray->model().features_;

    auto const baseConstants = environment->constants;
    using SelectorBindings = std::vector<std::pair<simfil::StringId, simfil::Value>>;
    auto installBindings =
        [&](FeatureLayerSelector const& selector) -> tl::expected<SelectorBindings, simfil::Error>
    {
        // Selector constants are compiled into SIMFIL programs. Restore the
        // environment baseline first so bindings neither leak between
        // selectors nor erase a same-named built-in constant.
        environment->constants = baseConstants;

        SelectorBindings fields;
        fields.reserve(selector.bindings_.size());
        for (auto const& [name, binding] : selector.bindings_) {
            if (name.empty()) {
                return tl::unexpected(simfil::Error{
                    simfil::Error::InvalidArguments,
                    "Feature selector binding names must not be empty.",
                });
            }
            auto id = evaluatorStrings->emplace(name);
            if (!id) {
                return tl::unexpected(id.error());
            }
            auto value = bindingValue(binding);
            environment->constants.insert_or_assign(name, value);
            fields.emplace_back(*id, std::move(value));
        }
        return fields;
    };

    for (size_t selectorIndex = 0; selectorIndex < selectors.size(); ++selectorIndex) {
        auto const& selector = selectors[selectorIndex];
        if (selector.canonicalFeatureId_) {
            continue;
        }
        if (cancelled()) {
            return std::vector<std::vector<model_ptr<Feature>>>(selectors.size());
        }

        auto representative = representativeByType.find(selector.typeId_);
        // Matching the old typed-scan behavior, an absent target type produces
        // no result without compiling an expression that has no valid root.
        if (representative == representativeByType.end()) {
            continue;
        }
        auto bindingFields = installBindings(selector);
        if (!bindingFields) {
            return tl::unexpected(bindingFields.error());
        }

        auto const rootSchema =
            static_cast<simfil::ModelNode const&>(*representative->second).schemaType();
        auto const& expression = selector.featureFilter_ ?
            *selector.featureFilter_ :
            *selector.featureIdExpression_;
        simfil::CompileOptions options{
            .any = selector.featureFilter_.has_value(),
            .rewriteMode = simfil::RewriteMode::Schema,
            .rootSchema = rootSchema,
        };
        auto compiled = compileCache.getOrCompile(
            expression,
            options,
            layerSchema(),
            bindingCompileContext(selector.bindings_),
            [&] { return simfil::compile(*environment, expression, options); });
        if (!compiled) {
            return tl::unexpected(compiled.error());
        }
        simfil::BoundExpression program(*compiled, *environment);

        auto makeContext = [&](model_ptr<Feature> const& feature)
        {
            auto context =
                simfil::model_ptr<simfil::OverlayNode>::make(simfil::Value::field(*feature));
            for (auto const& [id, value] : *bindingFields) {
                context->set(id, value);
            }
            context->set(StringPool::OverlayFeaturesStr, simfil::Value::field(featureArray));
            return context;
        };
        auto evaluate = [&](model_ptr<Feature> const& feature)
            -> tl::expected<std::vector<simfil::Value>, simfil::Error>
        {
            environment->warnings.clear();
            environment->traces.clear();
            try {
                PointQueryError::Capture pointErrors;
                auto values = program.eval(*makeContext(feature));
                pointErrors.rethrowIfFailed();
                environment->traces.clear();
                return values;
            }
            catch (PointQueryError const& error) {
                environment->traces.clear();
                return tl::unexpected(simfil::Error{simfil::Error::RuntimeError, error.what()});
            }
        };
        if (selector.featureFilter_) {
            for (auto const& feature : features) {
                if (cancelled()) {
                    return std::vector<std::vector<model_ptr<Feature>>>(selectors.size());
                }
                if (feature->typeId() != selector.typeId_) {
                    continue;
                }
                auto values = evaluate(feature);
                if (!values) {
                    return tl::unexpected(values.error());
                }
                if (filterMatches(*values)) {
                    results[selectorIndex].push_back(feature);
                }
            }
            continue;
        }

        // An ID expression runs once at the first feature of the requested type;
        // $features exposes the complete source layer for set-based lookup.
        auto values = evaluate(representative->second);
        if (!values) {
            return tl::unexpected(values.error());
        }

        std::set<std::string> seenIds;
        for (auto const& value : *values) {
            if (cancelled()) {
                return std::vector<std::vector<model_ptr<Feature>>>(selectors.size());
            }
            if (value.isa(simfil::ValueType::Null) || value.isa(simfil::ValueType::Undef)) {
                continue;
            }

            std::string canonicalId;
            if (value.isa(simfil::ValueType::String)) {
                canonicalId = value.as<simfil::ValueType::String>();
            }
            else if (value.isa(simfil::ValueType::Object)) {
                auto const* node = value.node();
                try {
                    auto featureId = node && node->owningModel() ?
                        node->owningModel()->resolve<FeatureId>(*node) :
                        model_ptr<FeatureId>{};
                    if (!featureId) {
                        return tl::unexpected(simfil::Error{
                            simfil::Error::InvalidArguments,
                            "A feature-ID expression returned an object that is not a FeatureId.",
                        });
                    }
                    if (featureId->externalMapId()) {
                        return tl::unexpected(simfil::Error{
                            simfil::Error::InvalidArguments,
                            "A feature-ID selector cannot resolve a foreign reference in the "
                            "current layer.",
                        });
                    }
                    canonicalId = featureId->toString();
                }
                catch (std::exception const&) {
                    return tl::unexpected(simfil::Error{
                        simfil::Error::InvalidArguments,
                        "A feature-ID expression returned an object that is not a FeatureId.",
                    });
                }
            }
            else {
                return tl::unexpected(simfil::Error{
                    simfil::Error::InvalidArguments,
                    fmt::format(
                        "A feature-ID expression returned unsupported {} value.",
                        simfil::valueType2String(value.type)),
                });
            }

            if (!seenIds.insert(canonicalId).second) {
                continue;
            }
            auto feature = find(canonicalId);
            if (feature && feature->typeId() == selector.typeId_) {
                results[selectorIndex].push_back(std::move(feature));
            }
        }
    }
    return results;
}

}  // namespace mapget
