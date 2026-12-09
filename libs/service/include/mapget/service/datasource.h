#pragma once
#include "mapget/model/coverage.h"

#include "cache.h"
#include "locate.h"
#include "object-discovery.h"
#include "authorization.h"

#include "mapget/model/featurelayer.h"
#include "mapget/model/display-labels.h"
#include "mapget/model/sourcedatalayer.h"

#include <chrono>
#include <optional>
#include <regex>

namespace mapget
{
/** Cheap cooperative probe for a whole shared tile job, not an individual request. */
using TileCancellationCheck = std::function<bool()>;

/** Retryable abandonment: cancelled loads must never be published as error tiles. */
class TileLoadCancelled : public std::exception
{
public:
    /** Identify cancellation without allocating an error message. */
    char const* what() const noexcept override { return "Tile load cancelled."; }
};

/** Header-name to full-match regular-expression alternatives used by auth gates. */
using AuthHeaderRegexMap = std::unordered_map<std::string, std::regex>;

/** Add one case-insensitive header-name alternative. Returns false for a duplicate name. */
bool addAuthHeaderRegexMatchOption(
    AuthHeaderRegexMap& alternatives,
    std::string header,
    std::regex re);

/** True when the gate is unrestricted or at least one configured header fully matches. */
[[nodiscard]] bool authHeadersMatch(
    AuthHeaderRegexMap const& alternatives,
    AuthHeaders const& clientHeaders);

/**
 * Request for one named binary attachment belonging to a feature tile.
 *
 * `sourceId_` is an optional catalog assertion used by Service admission;
 * datasource implementations route by the already resolved tile key.
 */
struct AttachmentRequest
{
    MapPartitionKey tileKey_;
    std::string name_;
    std::optional<std::string> sourceId_;
    SpatialExtentPolicy spatialExtentPolicy_;
};

/** Immutable payload and HTTP metadata returned by a datasource attachment. */
struct AttachmentResponse
{
    std::string name_;
    std::string mimeType_ = "application/octet-stream";
    std::shared_ptr<std::vector<uint8_t> const> bytes_;
    std::optional<std::string> etag_;
};

/**
 * Abstract class which defines the behavior of a mapget data source,
 * as expected by the mapget Service. Any derived data source must implement
 * the info() and fill() methods.
 */
class DataSource
{
public:
    using Ptr = std::shared_ptr<DataSource>;

    /** Release derived datasource resources when owned through the base interface. */
    virtual ~DataSource() = default;

    /**
     * Method which is called by a service to determine which map layers
     * can be served by this DataSource, and how many concurrent jobs this
     * primary datasource can process. The service enforces this limit
     * independently of its global worker count. Add-on fills remain nested in
     * their matching primary tile job and therefore share its concurrency.
     */
    virtual DataSourceInfo info() = 0;

    /**
     * Methods which get called up to DataSourceInfo::maxParallelJobs_ times in
     * parallel for a primary datasource by the service's homogeneous worker
     * pool. Add-on implementations must tolerate the matching primary source's
     * concurrency because their fills are composed inside those jobs.
     * @param featureTile A PartitionFeatureLayer object which this data source
     *  should fill according the available data. If any error occurs
     *  while doing so, the data source may use PartitionLayer::setError.
     *  To store any extra information of interest such as timings or sizes,
     *  PartitionLayer::setInfo() may be used.
     */
    virtual void fill(PartitionFeatureLayer::Ptr const& featureTile) = 0;
    virtual void fill(PartitionSourceDataLayer::Ptr const& sourceData) = 0;

    /** Cooperative fills; legacy datasources remain supported through the one-argument methods.
     * The probe becomes true when no consumers remain, the map is invalidated,
     * or the service shuts down. It describes the shared job, not one subscriber.
     * Poll between expensive steps and throw TileLoadCancelled, not setError().
     * The default checks before/after the legacy fill; it cannot interrupt its I/O.
     */
    virtual void fill(PartitionFeatureLayer::Ptr const& tile, TileCancellationCheck const& isCancelled);
    virtual void fill(PartitionSourceDataLayer::Ptr const& tile, TileCancellationCheck const& isCancelled);

    /**
     * Plan where and how the requested identity can be resolved.
     *
     * This method must be cheap, side-effect free, and independent of tile
     * contents: it must never call fill(), get(), fetch remote tile data, or
     * perform conversion. The service loads candidate tiles through its
     * ordinary cache/coalescing path and applies each portable selector.
     */
    virtual std::vector<LocateCandidate> locate(LocateRequest const& req);

    /**
     * Return object associations at the layer's tileAssociationLevel, without loading payloads.
     * The default reports Unavailable, distinct from Success with an empty object list.
     * Service calls run on shared workers under the same datasource permits as fill(), and may
     * overlap other datasource calls up to maxParallelJobs. Keep shared state thread-safe and
     * bound backend I/O: running discovery is not interruptible by the service.
     * Exceptions and invalid results become Failed responses at the service boundary.
     */
    virtual ObjectDiscoveryResult discoverObjects(ObjectDiscoveryRequest const& request);

    /**
     * Produce or return one named tile attachment.
     *
     * The default reports no attachment. Implementations may retain values
     * produced during fill() or construct them lazily. The returned name must
     * equal the requested name.
     */
    virtual std::optional<AttachmentResponse> attachment(AttachmentRequest const& request);

    /**
     * Estimate memory retained exclusively by this datasource instance.
     *
     * Implementations must be cheap, thread-safe, and perform no I/O. They
     * should exclude service-owned caches, tile models, and metadata snapshots.
     * The default returns no measurement rather than inventing a value.
     */
    [[nodiscard]] virtual std::optional<uint64_t> estimatedRetainedMemoryBytes() const;

    /** Called on a service cache miss with the provider's original metadata snapshot.
     * Return a fresh, exclusively owned mutable model. The service may translate its
     * schema domains and merge add-ons before caching; overrides must not return a
     * cached model shared with other requests. The default constructs and fills a model.
     */
    virtual PartitionLayer::Ptr
    get(MapPartitionKey const& k,
        Cache::Ptr& cache,
        DataSourceInfo const& info,
        PartitionLayer::LoadStateCallback loadStateCallback = {},
        TileCancellationCheck const& isCancelled = {});

    /** Add an authorization header-regex pair for this datasource. */
    void requireAuthHeaderRegexMatchOption(std::string header, std::regex re);

    /** Require one exact verified claim, in addition to all existing datasource gates. */
    void requireAuthClaim(std::string pointer, std::string expected);

    /**
     * Require a matching header alternative AND every configured verified-claim rule.
     */
    [[nodiscard]] bool isDataSourceAuthorized(ClientAuthorization const& authorization) const;

    /**
     * Set a TTL fallback for successful nonempty tile/object payloads.
     * A value of 0ms means infinite TTL; nullopt inherits the service default.
     * Explicit payload TTLs win. Errors and empty payloads use their separate retry policy.
     */
    void setTtl(std::optional<std::chrono::milliseconds> ttl);

    /** Get the currently configured TTL fallback (if any). */
    [[nodiscard]] std::optional<std::chrono::milliseconds> ttl() const;

    /** Configure before service registration. Omission inherits the service error policy;
     * zero disables expiry even if the failed payload supplies a positive TTL. Positive
     * values cap its lifetime without extending a shorter producer TTL. Negatives throw.
     */
    void setErrorTileTtl(std::optional<std::chrono::milliseconds> ttl);

    /** Return the source override, distinguishing inherited policy from explicit zero. */
    [[nodiscard]] std::optional<std::chrono::milliseconds> errorTileTtl() const;

    /** Configure the same policy for successful source payloads without roots.
     * This does not apply to empty filter results. Set before service registration.
     */
    void setEmptyTileTtl(std::optional<std::chrono::milliseconds> ttl);

    /** Return the successful-empty source override, or nullopt to inherit. */
    [[nodiscard]] std::optional<std::chrono::milliseconds> emptyTileTtl() const;

    /** Called when a cached tile was present but expired. Default no-op. */
    virtual void onCacheExpired(
        const MapPartitionKey& /*tileKey*/,
        std::chrono::system_clock::time_point /*expiredAt*/)
    {
        // Nothing to do.
    }

    /** Configure presentation rules before registering this datasource. */
    void setDisplayLabels(DisplayLabelRules rules);

    /** Rules apply to this source, including its composed add-on layers. */
    [[nodiscard]] DisplayLabelRules const& displayLabels() const;

protected:
    DisplayLabelRules displayLabels_;
    /** Last dictionary ID persisted by the cache, used for differential remote updates. */
    static StringId
    cachedStringPoolOffset(std::string const& stringPoolId, Cache::Ptr const& cache);

    /** Map of authorization header-regex pairs which can be entered into the datasource YAML config. */
    AuthHeaderRegexMap authHeaderAlternatives_;

    /** All claim rules must match; unlike header alternatives these are cumulative. */
    AuthClaimRequirements requiredClaims_;

    /** TTL fallback applied to generated tiles (0 = infinite, unset = use service default). */
    std::optional<std::chrono::milliseconds> ttl_;

    /** Source retry overrides; nullopt inherits, zero disables expiry. */
    std::optional<std::chrono::milliseconds> errorTileTtl_;
    std::optional<std::chrono::milliseconds> emptyTileTtl_;
};

}  // namespace mapget
