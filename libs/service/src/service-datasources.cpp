#include "service-datasources.h"

#include "fmt/format.h"
#include "mapget/log.h"
#include "mapget/model/stream.h"
#include "service-impl.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <regex>

namespace mapget
{
namespace
{

/** Read the optional cheap config enable flag without rejecting legacy rows. */
bool isDataSourceDescriptorEnabled(YAML::Node const& descriptor)
{
    if (!descriptor["enabled"].IsDefined()) {
        return true;
    }
    try {
        return descriptor["enabled"].as<bool>(true);
    }
    catch (...) {
        return true;
    }
}

/** Apply descriptor-only auth rules before a datasource instance exists. */
bool isDescriptorAuthorized(
    DataSourceDescriptor const& descriptor,
    std::optional<ClientAuthorization> const& clientAuthorization)
{
    if (!clientAuthorization) {
        return true;
    }
    return authHeadersMatch(descriptor.authHeaderAlternatives, clientAuthorization->headers) &&
        clientAuthorization->matches(descriptor.requiredClaims);
}

/** Drop non-finite progress and clamp reported percentages to the wire range. */
std::optional<float> normalizeProgressPercentage(std::optional<float> progress)
{
    if (!progress || !std::isfinite(*progress)) {
        return std::nullopt;
    }
    return std::clamp(*progress, 0.0f, 100.0f);
}

/** Copy the lightweight fields carried by an interactive catalog delta. */
DataSourceCatalogSourceUpdate makeSourceCatalogSourceUpdate(DataSourceCatalogEntry const& entry)
{
    return DataSourceCatalogSourceUpdate{
        .descriptor = entry.descriptor,
        .status = entry.status,
        .statusMessage = entry.statusMessage,
        .progress = entry.progress,
        .retrying = entry.retrying,
        .dataSource = entry.dataSource,
    };
}

}  // namespace
}  // namespace mapget

namespace mapget::detail
{
struct RegisteredDataSource::CoverageCache
{
    struct Entry
    {
        std::once_flag once;
        std::optional<CoverageQuery> query;
        std::atomic_size_t bytes = 0;
    };
    std::mutex mutex;
    std::map<std::string, Entry> entries;
};

void RegisteredDataSource::prepareCoverage()
{
    coverage = std::make_shared<CoverageCache>();
}

bool RegisteredDataSource::permits(std::string const& layerId, PartitionId partition) const
{
    if (partition.kind() != PartitionKind::Tile || !partition.tileId().isValid())
        return true;
    auto layer = info->getLayer(layerId, false);
    if (!layer || layer->serviceMetadata_)
        return true;
    if (layer->coverageDomain_)
        return CoverageQuery(*layer).permits(partition.tileId());

    // Legacy inline layers share one query per published snapshot. Held requests pin
    // this registration; cache entries are never erased or moved while it is alive.
    CoverageCache::Entry* entry;
    {
        std::lock_guard lock(coverage->mutex);
        entry = &coverage->entries[layerId];
    }
    std::call_once(
        entry->once,
        [&]
        {
            entry->query.emplace(*layer);
            entry->bytes.store(entry->query->retainedMemoryBytes(), std::memory_order_relaxed);
        });
    return entry->query->permits(partition.tileId());
}

size_t RegisteredDataSource::preparedCoverageBytes(std::set<CoverageDomain const*>& counted) const
{
    size_t bytes = 0;
    for (auto const& [id, layer] : info->layers_) {
        if (layer->coverageDomain_ && counted.insert(layer->coverageDomain_.get()).second)
            bytes += layer->coverageDomain_->preparedMemoryBytes();
    }
    std::lock_guard lock(coverage->mutex);
    for (auto const& [id, entry] : coverage->entries) {
        bytes += entry.bytes.load(std::memory_order_relaxed);
    }
    return bytes;
}

bool RegisteredDataSource::authorized(std::optional<ClientAuthorization> const& headers) const
{
    if (!headers)
        return true;
    if (!dataSource->isDataSourceAuthorized(*headers))
        return false;
    return std::ranges::all_of(
        addOns,
        [&](auto const& addon) { return addon->dataSource->isDataSourceAuthorized(*headers); });
}

std::shared_ptr<LayerInfo> cloneLayerInfo(LayerInfo const& info)
{
    // Availability/routing belongs to the source snapshot; finalized schema storage is shared.
    return std::make_shared<LayerInfo>(info);
}

DataSourceInfo cloneDataSourceInfo(DataSourceInfo const& info)
{
    info.validateIdentifiers();
    info.validateSchema();

    auto result = info;
    if (result.protocolVersion_ == Version{}) {
        result.protocolVersion_ = TileLayerStream::CurrentProtocolVersion;
    }
    result.layers_.clear();
    result.layers_.reserve(info.layers_.size());
    for (auto const& [layerId, layerInfo] : info.layers_) {
        if (!layerInfo) {
            raise(fmt::format(
                "Datasource '{}' has null LayerInfo for layer '{}'.",
                info.stringPoolId_,
                layerId));
        }
        result.layers_.try_emplace(layerId, cloneLayerInfo(*layerInfo));
    }
    return result;
}

RegisteredDataSource::Ptr
DataSourceRegistry::add(DataSource::Ptr dataSource, std::optional<std::string> sourceId)
{
    if (!dataSource) {
        raise("Tried to add a null data source.");
    }

    auto metadata = cloneDataSourceInfo(dataSource->info());
    dataSource->displayLabels().apply(metadata);
    auto info = std::make_shared<DataSourceInfo const>(std::move(metadata));
    if (info->stringPoolId_.empty()) {
        raise("Tried to register a datasource with an empty string-pool ID.");
    }
    if (info->maxParallelJobs_ <= 0) {
        raise("Datasource maxParallelJobs must be greater than zero.");
    }

    std::unique_lock lock(mutex_);
    for (auto const& existing : sources_) {
        if (existing->dataSource == dataSource) {
            raise("Tried to register the same datasource instance twice.");
        }
        if (existing->info->stringPoolId_ == info->stringPoolId_) {
            raise(fmt::format(
                "Data source with node ID '{}' already registered!",
                info->stringPoolId_));
        }
        if (!info->isAddOn_ && !existing->info->isAddOn_ && existing->info->mapId_ == info->mapId_)
        {
            raise(fmt::format(
                "Primary data source for map '{}' is already registered.",
                info->mapId_));
        }
    }

    auto effectiveSourceId = sourceId ?
        std::move(*sourceId) :
        fmt::format("runtime-source-{}", nextRuntimeSourceId_++);
    if (effectiveSourceId.empty()) {
        raise("Data source catalog sourceId must not be empty.");
    }
    if (std::ranges::any_of(
            sources_,
            [&](auto const& existing) { return existing->sourceId == effectiveSourceId; }))
    {
        raise(fmt::format(
            "Data source catalog sourceId '{}' is already registered.",
            effectiveSourceId));
    }

    auto registered = std::make_shared<RegisteredDataSource>(RegisteredDataSource{
        .dataSource = std::move(dataSource),
        .info = info,
        .nativeInfo = std::move(info),
        .sourceId = std::move(effectiveSourceId),
    });
    registered->metadataMemory = registered->info->memoryUsage(false).total();
    registered->prepareCoverage();
    auto next = sources_;
    next.push_back(registered);
    compose(next);  // Failure leaves the published registry and all running generations untouched.
    sources_ = std::move(next);
    rememberSchemas();
    return sources_.back();
}

RegisteredDataSource::Ptr DataSourceRegistry::remove(DataSource::Ptr const& dataSource)
{
    std::unique_lock lock(mutex_);
    auto const found = std::ranges::find_if(
        sources_,
        [&](auto const& source) { return source->dataSource == dataSource; });
    if (found == sources_.end()) {
        return {};
    }
    auto removed = *found;
    auto next = sources_;
    std::erase(next, removed);
    compose(next);
    sources_ = std::move(next);
    rememberSchemas();
    return removed;
}

std::vector<RegisteredDataSource::Ptr> DataSourceRegistry::snapshot() const
{
    std::shared_lock lock(mutex_);
    return sources_;
}

std::vector<RegisteredDataSource::Ptr> DataSourceRegistry::matchingPrimarySources(
    std::string_view mapId,
    std::string_view layerId,
    std::optional<std::string> const& sourceId) const
{
    std::vector<RegisteredDataSource::Ptr> result;
    std::shared_lock lock(mutex_);
    for (auto const& source : sources_) {
        if (source->info->isAddOn_ || source->info->mapId_ != mapId ||
            !source->info->layers_.contains(std::string(layerId)))
        {
            continue;
        }
        if (sourceId && source->sourceId != *sourceId) {
            continue;
        }
        result.push_back(source);
    }
    return result;
}

std::vector<RegisteredDataSource::Ptr> DataSourceRegistry::addOnSources() const
{
    std::vector<RegisteredDataSource::Ptr> result;
    std::shared_lock lock(mutex_);
    for (auto const& source : sources_) {
        if (source->info->isAddOn_) {
            result.push_back(source);
        }
    }
    return result;
}

std::vector<DataSourceInfo>
DataSourceRegistry::infos(std::optional<ClientAuthorization> const& clientAuthorization) const
{
    auto sources = snapshot();
    std::vector<DataSourceInfo> result;
    result.reserve(sources.size());
    for (auto const& source : sources) {
        if (source->authorized(clientAuthorization)) {
            result.push_back(cloneDataSourceInfo(*source->info));
        }
    }
    return result;
}

size_t DataSourceRegistry::size() const
{
    std::shared_lock lock(mutex_);
    return sources_.size();
}

bool DataSourceRegistry::empty() const
{
    std::shared_lock lock(mutex_);
    return sources_.empty();
}

}  // namespace mapget::detail

namespace mapget
{

Service::Impl::Impl(
    Cache::Ptr cache,
    bool useDataSourceConfig,
    std::optional<std::chrono::milliseconds> defaultTtl,
    size_t workerCount,
    std::chrono::milliseconds errorTileTtl,
    std::chrono::milliseconds emptyTileTtl)
    : scheduler_(
          dataSources_,
          std::move(cache),
          defaultTtl,
          workerCount,
          errorTileTtl,
          emptyTileTtl)
{
    if (!useDataSourceConfig) {
        return;
    }
    configSubscription_ = DataSourceConfigService::get().subscribeWithReload(
        [this](auto&& configNodes, bool retryFailed) { applyDataSourceConfig(configNodes, retryFailed); },
        [this](std::string const& error)
        {
            DataSourceCatalogChange change;
            {
                std::unique_lock lock(catalogMutex_);
                if (sourceConfigStatus_ == "error" && sourceConfigStatusMessage_ == error) return;
                sourceConfigStatus_ = "error";
                sourceConfigStatusMessage_ = error;
                change = markSourceCatalogChangedLocked("config-error");
            }
            notifySourceCatalogChanged(change);
        });
}

Service::Impl::~Impl()
{
    // Stop constructors first so no source can be published while the worker
    // pool drains request-owned closures.
    shuttingDown_ = true;
    sourceCatalogReadyCv_.notify_all();
    configSubscription_.reset();

    std::vector<ConstructionThread> constructionThreads;
    {
        std::unique_lock lock(catalogMutex_);
        requestStopForConstructionThreadsLocked();
        constructionThreads.swap(dataSourceConstructionThreads_);
    }
    constructionSlotCv_.notify_all();
    for (auto& construction : constructionThreads) {
        if (construction.thread.joinable()) {
            construction.thread.join();
        }
    }

    scheduler_.stop();
    dataSourcesFromConfig_.clear();
}

DataSourceCatalogChange Service::Impl::markSourceCatalogChangedLocked(
    std::string reason,
    DataSourceCatalogEntry const* sourceUpdate)
{
    auto change = DataSourceCatalogChange{
        .revision = ++sourceCatalogRevision_,
        .reason = std::move(reason),
    };
    if (sourceUpdate) {
        change.sourceUpdate = makeSourceCatalogSourceUpdate(*sourceUpdate);
    }
    return change;
}

bool Service::Impl::sourceCatalogReloadDoneLocked() const
{
    return shuttingDown_.load(std::memory_order_relaxed) ||
        std::ranges::none_of(
               sourceCatalog_,
               [](auto const& entry)
               { return entry.status == DataSourceCatalogStatus::Initializing; });
}

void Service::Impl::notifySourceCatalogChanged(DataSourceCatalogChange const& change)
{
    sourceCatalogReadyCv_.notify_all();
    std::vector<Service::DataSourceCatalogCallback> callbacks;
    {
        std::lock_guard lock(sourceCatalogCallbacksMutex_);
        callbacks.reserve(sourceCatalogCallbacks_.size());
        for (auto const& [_, callback] : sourceCatalogCallbacks_) {
            callbacks.push_back(callback);
        }
    }
    for (auto const& callback : callbacks) {
        try {
            callback(change);
        }
        catch (std::exception const& error) {
            log().warn("Datasource catalog callback failed: {}", error.what());
        }
        catch (...) {
            log().warn("Datasource catalog callback failed with a non-standard exception.");
        }
    }
}

void Service::Impl::pruneCompletedConstructionThreadsLocked()
{
    std::erase_if(
        dataSourceConstructionThreads_,
        [](ConstructionThread& construction)
        {
            if (!construction.done || !construction.done->load(std::memory_order_acquire)) {
                return false;
            }
            if (construction.thread.joinable()) {
                construction.thread.join();
            }
            return true;
        });
}

void Service::Impl::requestStopForConstructionThreadsLocked()
{
    for (auto& construction : dataSourceConstructionThreads_) {
        if (construction.stopRequested) {
            construction.stopRequested->store(true, std::memory_order_release);
        }
    }
    constructionSlotCv_.notify_all();
}

bool Service::Impl::acquireConstructionSlot(std::shared_ptr<std::atomic_bool> const& stopRequested)
{
    std::unique_lock lock(constructionSlotMutex_);
    constructionSlotCv_.wait(
        lock,
        [&]
        {
            return shuttingDown_.load(std::memory_order_relaxed) ||
                (stopRequested && stopRequested->load(std::memory_order_acquire)) ||
                activeDataSourceConstructions_ < maxConcurrentDataSourceConstructions_;
        });
    if (shuttingDown_.load(std::memory_order_relaxed) ||
        (stopRequested && stopRequested->load(std::memory_order_acquire)))
    {
        return false;
    }
    ++activeDataSourceConstructions_;
    return true;
}

void Service::Impl::releaseConstructionSlot()
{
    {
        std::lock_guard lock(constructionSlotMutex_);
        if (activeDataSourceConstructions_ > 0) {
            --activeDataSourceConstructions_;
        }
    }
    constructionSlotCv_.notify_all();
}

bool Service::Impl::isCurrentConstruction(uint64_t generation) const
{
    std::shared_lock lock(catalogMutex_);
    return constructionRows_.contains(generation) && !shuttingDown_.load(std::memory_order_relaxed);
}

DataSourceCatalogEntry* Service::Impl::constructionEntryLocked(uint64_t generation)
{
    auto row = constructionRows_.find(generation);
    if (row == constructionRows_.end() || shuttingDown_) return nullptr;
    auto entry = std::ranges::find_if(sourceCatalog_, [&](auto const& candidate) {
        return candidate.descriptor.configIndex == row->second;
    });
    return entry == sourceCatalog_.end() ? nullptr : &*entry;
}

void Service::Impl::updateCatalogStatusMessage(
    uint64_t generation,
    std::string message)
{
    std::optional<DataSourceCatalogChange> change;
    {
        std::unique_lock lock(catalogMutex_);
        auto entry = constructionEntryLocked(generation);
        if (!entry || entry->statusMessage == message) {
            return;
        }
        entry->statusMessage = std::move(message);
        change = markSourceCatalogChangedLocked("status-message", &*entry);
    }
    notifySourceCatalogChanged(*change);
}

void Service::Impl::updateCatalogProgress(
    uint64_t generation,
    std::optional<float> progress)
{
    progress = normalizeProgressPercentage(progress);
    std::optional<DataSourceCatalogChange> change;
    {
        std::unique_lock lock(catalogMutex_);
        auto entry = constructionEntryLocked(generation);
        if (!entry || entry->progress == progress) {
            return;
        }
        entry->progress = progress;
        change = markSourceCatalogChangedLocked("progress", &*entry);
    }
    notifySourceCatalogChanged(*change);
}

void Service::Impl::markCatalogConstructionFailed(
    uint64_t generation,
    std::string message,
    bool retrying)
{
    std::optional<DataSourceCatalogChange> change;
    {
        std::unique_lock lock(catalogMutex_);
        auto entry = constructionEntryLocked(generation);
        if (!entry) {
            return;
        }
        if (entry->status != DataSourceCatalogStatus::Failed)
            ++dataSourceConstructionFailed_;
        entry->status = DataSourceCatalogStatus::Failed;
        entry->retrying = retrying;
        entry->statusMessage = std::move(message);
        entry->progress.reset();
        change = markSourceCatalogChangedLocked("status", &*entry);
    }
    notifySourceCatalogChanged(*change);
}

bool Service::Impl::markCatalogConstructionReady(
    uint64_t generation,
    DataSource::Ptr const& dataSource,
    std::optional<std::string> sourceId)
{
    std::optional<DataSourceCatalogChange> change;
    std::function<void()> complete;
    {
        std::unique_lock lock(catalogMutex_);
        auto entry = constructionEntryLocked(generation);
        if (!entry) {
            return false;
        }
        // Retain every registration in the current catalog generation so a
        // superseding reload can withdraw it, including during add-on invalidation.
        auto source = dataSources_.add(dataSource, std::move(sourceId));
        complete = synchronizeDataSourcesLocked();
        entry->dataSource = source->dataSource;
        entry->info = source->info;
        dataSourcesFromConfig_.push_back(source->dataSource);
        if (entry->status == DataSourceCatalogStatus::Failed)
            --dataSourceConstructionFailed_;
        entry->status = DataSourceCatalogStatus::Ready;
        entry->retrying = false;
        entry->statusMessage.clear();
        entry->progress.reset();
        // A contribution can change another row's artifact and authorization as well.
        // Such changes require a coherent catalog refresh, not a status-only delta.
        change = source->info->isAddOn_ || !source->addOns.empty() ?
            markSourceCatalogChangedLocked("schema") :
            markSourceCatalogChangedLocked("status", &*entry);
    }
    complete();
    notifySourceCatalogChanged(*change);
    return true;
}

void Service::Impl::launchDataSourceConstruction(
    uint64_t generation,
    YAML::Node configNode,
    DataSourceDescriptor descriptor)
{
    auto done = std::make_shared<std::atomic_bool>(false);
    auto stopRequested = std::make_shared<std::atomic_bool>(false);
    auto const configIndex = descriptor.configIndex;
    auto sourceId = descriptor.sourceId;
    dataSourceConstructionThreads_.push_back(ConstructionThread{
        .generation = generation,
        .thread = std::thread(
            [this,
             generation,
             configNode = std::move(configNode),
             configIndex,
             sourceId = std::move(sourceId),
             done,
             stopRequested]() mutable
            {
                auto slotAcquired = false;
                auto finish = [&]
                {
                    if (slotAcquired) {
                        releaseConstructionSlot();
                    }
                    done->store(true, std::memory_order_release);
                };
                try {
                    size_t retryAttempt = 0;
                    while (!stopRequested->load(std::memory_order_acquire)) {
                        slotAcquired = acquireConstructionSlot(stopRequested);
                        if (!slotAcquired || !isCurrentConstruction(generation)) {
                            finish();
                            return;
                        }

                        std::string lastStatusMessage;
                        DataSourceInitContext context{
                            .setStatusMessage =
                                [this, generation, &lastStatusMessage](std::string message)
                            {
                                lastStatusMessage = message;
                                updateCatalogStatusMessage(generation, std::move(message));
                            },
                            .setProgress =
                                [this, generation](std::optional<float> progress)
                            { updateCatalogProgress(generation, progress); },
                            .isCancelled =
                                [this, generation, stopRequested]
                            {
                                return stopRequested->load(std::memory_order_acquire) ||
                                    !isCurrentConstruction(generation);
                            },
                        };
                        context.retryAttempt = retryAttempt;
                        context.cacheDefaults = scheduler_.cacheDefaults();
                        auto dataSource =
                            DataSourceConfigService::get().makeDataSource(configNode, context);
                        if (!dataSource) {
                            if (isCurrentConstruction(generation)) {
                                if (lastStatusMessage.empty()) {
                                    lastStatusMessage = fmt::format(
                                        "Failed to make datasource at index {}.",
                                        configIndex);
                                }
                                markCatalogConstructionFailed(
                                    generation,
                                    context.retryAfter && context.retryAfter->count() > 0 ?
                                    fmt::format("{} Retrying in {} ms.", lastStatusMessage, context.retryAfter->count()) :
                                    lastStatusMessage,
                                    context.retryAfter && context.retryAfter->count() > 0 && !context.isCancelled());
                            }
                            if (!context.retryAfter || context.retryAfter->count() <= 0 || context.isCancelled())
                                break;
                            // Waiting sources must not occupy a construction permit.
                            releaseConstructionSlot();
                            slotAcquired = false;
                            std::unique_lock retryLock(constructionSlotMutex_);
                            constructionSlotCv_.wait_for(retryLock, *context.retryAfter, [&] {
                                return stopRequested->load(std::memory_order_acquire) || shuttingDown_;
                            });
                            if (retryAttempt != std::numeric_limits<size_t>::max()) ++retryAttempt;
                            continue;
                        }
                        if (!isCurrentConstruction(generation)) {
                            finish();
                            return;
                        }

                        markCatalogConstructionReady(
                            generation,
                            dataSource,
                            std::move(sourceId));
                        break;
                    }
                }
                catch (std::exception const& error) {
                    if (isCurrentConstruction(generation)) {
                        auto message = fmt::format(
                            "Exception while making datasource at index {}: {}",
                            configIndex,
                            error.what());
                        log().error("{}", message);
                        markCatalogConstructionFailed(generation, std::move(message));
                    }
                }
                catch (...) {
                    if (isCurrentConstruction(generation)) {
                        auto message = fmt::format(
                            "Unknown exception while making datasource at index {}.", configIndex);
                        log().error("{}", message);
                        markCatalogConstructionFailed(generation, std::move(message));
                    }
                }
                finish();
            }),
        .done = std::move(done),
        .stopRequested = std::move(stopRequested),
    });
}

void Service::Impl::applyDataSourceConfig(std::vector<YAML::Node> const& configNodes, bool retryFailedSources)
{
    // Compute config-owned hashes before taking the catalog lock, preserving
    // the config -> catalog lock order used by subscription callbacks.
    std::vector<std::string> fingerprints;
    fingerprints.reserve(configNodes.size());
    for (auto const& node : configNodes) {
        fingerprints.push_back(DataSourceConfigService::get().dataSourceConfigFingerprint(node));
    }
    std::vector<DataSource::Ptr> previousDataSources;
    std::vector<std::pair<YAML::Node, DataSourceDescriptor>> constructionInputs;
    DataSourceCatalogChange change;
    {
        std::unique_lock lock(catalogMutex_);
        pruneCompletedConstructionThreadsLocked();
        previousDataSources.swap(dataSourcesFromConfig_);
        dataSourceConstructionFailed_ = 0;
        auto previousCatalog = std::move(sourceCatalog_);
        sourceCatalog_.clear();
        sourceCatalog_.reserve(configNodes.size());
        sourceConfigStatus_ = "ok";
        sourceConfigStatusMessage_.clear();
        auto previousIds = std::move(dataSourceConstructionIds_);
        dataSourceConstructionIds_.assign(configNodes.size(), 0);
        constructionRows_.clear();

        auto index = uint32_t{0};
        for (auto const& configNode : configNodes) {
            if (!isDataSourceDescriptorEnabled(configNode)) {
                ++index;
                continue;
            }
            auto descriptor = DataSourceConfigService::get().describeDataSource(configNode, index);
            auto previous = std::ranges::find_if(
                previousCatalog,
                [&](auto const& entry)
                {
                    auto const oldIndex = entry.descriptor.configIndex;
                    return (entry.status == DataSourceCatalogStatus::Ready || !retryFailedSources) &&
                        oldIndex < previousIds.size() && previousIds[oldIndex] != 0 &&
                        entry.descriptor.sourceId == descriptor.sourceId &&
                        oldIndex < dataSourceConfigFingerprints_.size() &&
                        dataSourceConfigFingerprints_[oldIndex] == fingerprints[index];
                });
            if (previous != previousCatalog.end()) {
                // Retain the actual registration, not just its namespace ID:
                // cached tiles, dictionary contents and in-flight work belong to it.
                auto id = previousIds[previous->descriptor.configIndex];
                previousIds[previous->descriptor.configIndex] = 0;
                dataSourceConstructionIds_[index] = id;
                constructionRows_[id] = index;
                if (previous->dataSource) {
                    std::erase(previousDataSources, previous->dataSource);
                    dataSourcesFromConfig_.push_back(previous->dataSource);
                }
                if (previous->status == DataSourceCatalogStatus::Failed)
                    ++dataSourceConstructionFailed_;
                previous->descriptor = std::move(descriptor);
                sourceCatalog_.push_back(std::move(*previous));
                ++index;
                continue;
            }
            auto id = ++nextConstructionId_;
            dataSourceConstructionIds_[index] = id;
            constructionRows_[id] = index;
            sourceCatalog_.push_back(DataSourceCatalogEntry{
                .descriptor = descriptor,
                .status = DataSourceCatalogStatus::Initializing,
                .statusMessage = "Initializing datasource.",
            });
            constructionInputs.emplace_back(configNode, std::move(descriptor));
            ++index;
        }
        for (auto& construction : dataSourceConstructionThreads_) {
            if (!constructionRows_.contains(construction.generation))
                construction.stopRequested->store(true, std::memory_order_release);
        }
        constructionSlotCv_.notify_all();
        dataSourceConfigFingerprints_ = std::move(fingerprints);
        change = markSourceCatalogChangedLocked("reload");
    }

    log().info(
        "Config changed. Removing {} datasources and initializing {}.",
        previousDataSources.size(),
        constructionInputs.size());
    for (auto const& dataSource : previousDataSources) {
        removeDataSource(dataSource, false);
    }
    // Silent withdrawals still advance the snapshot fence. Publish the revision
    // after the last removal, not the pre-withdrawal revision captured above.
    change.revision = getSourceCatalogRevision();
    notifySourceCatalogChanged(change);

    std::unique_lock lock(catalogMutex_);
    for (auto& [configNode, descriptor] : constructionInputs) {
        auto id = dataSourceConstructionIds_[descriptor.configIndex];
        launchDataSourceConstruction(id, std::move(configNode), std::move(descriptor));
    }
}

detail::RegisteredDataSource::Ptr Service::Impl::addDataSource(
    DataSource::Ptr const& dataSource,
    bool publishCatalogChange,
    std::optional<std::string> sourceId)
{
    detail::RegisteredDataSource::Ptr registered;
    DataSourceCatalogChange change;
    std::function<void()> complete;
    {
        // Catalog snapshots acquire this lock before reading the ready-source
        // registry, keeping the returned revision and source list atomic.
        std::unique_lock lock(catalogMutex_);
        registered = dataSources_.add(dataSource, std::move(sourceId));
        complete = synchronizeDataSourcesLocked();
        change = markSourceCatalogChangedLocked("added");
    }
    complete();
    if (publishCatalogChange) {
        notifySourceCatalogChanged(change);
    }
    return registered;
}

void Service::Impl::removeDataSource(DataSource::Ptr const& dataSource, bool publishCatalogChange)
{
    detail::RegisteredDataSource::Ptr registered;
    DataSourceCatalogChange change;
    std::function<void()> complete;
    {
        // Preserve the catalog -> registry -> scheduler lock order used by
        // registration and snapshot assembly.
        std::unique_lock lock(catalogMutex_);
        registered = dataSources_.remove(dataSource);
        if (!registered) {
            return;
        }
        complete = synchronizeDataSourcesLocked();
        // Suppressing a separate notification must not suppress the fence used
        // by schema responses which may be encoding an earlier registry snapshot.
        change = markSourceCatalogChangedLocked("removed");
    }
    complete();
    if (publishCatalogChange) {
        notifySourceCatalogChanged(change);
    }
}

std::function<void()> Service::Impl::synchronizeDataSourcesLocked()
{
    auto sources = dataSources_.snapshot();
    for (auto& entry : sourceCatalog_) {
        auto current = std::ranges::find_if(
            sources,
            [&](auto const& source) { return source->dataSource == entry.dataSource; });
        if (current != sources.end())
            entry.info = (*current)->info;
    }
    return scheduler_.synchronizeDataSources(sources);
}

std::vector<DataSourceInfo>
Service::Impl::getDataSourceInfos(std::optional<ClientAuthorization> const& clientAuthorization) const
{
    return dataSources_.infos(clientAuthorization);
}

DataSourceCatalogSnapshot Service::Impl::getSourceCatalog(
    std::optional<ClientAuthorization> const& clientAuthorization,
    bool waitUntilReloadDone) const
{
    DataSourceCatalogSnapshot snapshot;
    std::shared_lock lock(catalogMutex_);
    if (waitUntilReloadDone) {
        sourceCatalogReadyCv_.wait(lock, [this] { return sourceCatalogReloadDoneLocked(); });
    }
    snapshot.revision = sourceCatalogRevision_;
    snapshot.configStatus = sourceConfigStatus_;
    snapshot.configStatusMessage = sourceConfigStatusMessage_;
    auto sources = dataSources_.snapshot();
    if (!sourceCatalog_.empty()) {
        snapshot.sources.reserve(sourceCatalog_.size());
        for (auto const& entry : sourceCatalog_) {
            auto registered = std::ranges::find_if(
                sources,
                [&](auto const& source) { return source->dataSource == entry.dataSource; });
            auto const authorized = registered != sources.end() ?
                (*registered)->authorized(clientAuthorization) :
                entry.dataSource ?
                (!clientAuthorization || entry.dataSource->isDataSourceAuthorized(*clientAuthorization)) :
                isDescriptorAuthorized(entry.descriptor, clientAuthorization);
            if (authorized) {
                snapshot.sources.push_back(entry);
            }
        }
        return snapshot;
    }
    // Runtime-only catalogs use the ready registry as their source list. Keep
    // the catalog lock while taking that snapshot so its revision describes
    // exactly the returned rows.
    snapshot.sources.reserve(sources.size());
    auto configIndex = uint32_t{0};
    for (auto const& source : sources) {
        auto const currentIndex = configIndex++;
        if (!source->authorized(clientAuthorization)) {
            continue;
        }
        snapshot.sources.push_back(DataSourceCatalogEntry{
            .descriptor =
                DataSourceDescriptor{
                    .configIndex = currentIndex,
                    .sourceId = source->sourceId,
                    .type = "",
                    .displayName =
                        fmt::format("datasource-{}-{}", currentIndex, source->info->mapId_),
                    .addOn = source->info->isAddOn_,
                },
            .status = DataSourceCatalogStatus::Ready,
            .dataSource = source->dataSource,
            .info = source->info,
        });
    }
    return snapshot;
}

uint64_t Service::Impl::getSourceCatalogRevision() const
{
    std::shared_lock lock(catalogMutex_);
    return sourceCatalogRevision_;
}

bool Service::Impl::isSourceCatalogChangeVisible(
    DataSourceCatalogChange const& change,
    std::optional<ClientAuthorization> const& clientAuthorization) const
{
    if (!change.sourceUpdate) {
        return true;
    }
    auto const& source = *change.sourceUpdate;
    if (source.dataSource) {
        for (auto const& registered : dataSources_.snapshot())
            if (registered->dataSource == source.dataSource)
                return registered->authorized(clientAuthorization);
        return !clientAuthorization || source.dataSource->isDataSourceAuthorized(*clientAuthorization);
    }
    return isDescriptorAuthorized(source.descriptor, clientAuthorization);
}

uint64_t Service::Impl::addSourceCatalogCallback(Service::DataSourceCatalogCallback callback)
{
    if (!callback) {
        return 0;
    }
    std::lock_guard lock(sourceCatalogCallbacksMutex_);
    auto const id = nextSourceCatalogCallbackId_++;
    sourceCatalogCallbacks_[id] = std::move(callback);
    return id;
}

void Service::Impl::removeSourceCatalogCallback(uint64_t id)
{
    if (!id) {
        return;
    }
    std::lock_guard lock(sourceCatalogCallbacksMutex_);
    sourceCatalogCallbacks_.erase(id);
}

LayerRequestContext Service::Impl::resolveLayerRequest(
    std::string const& mapId,
    std::string const& layerId,
    std::optional<ClientAuthorization> const& clientAuthorization,
    std::optional<std::string> const& sourceId,
    detail::RegisteredDataSource::Ptr* selected) const
{
    if (selected)
        selected->reset();
    LayerRequestContext result;
    auto const matches = dataSources_.matchingPrimarySources(mapId, layerId, sourceId);
    auto unauthorized = false;
    auto foundAuthorized = false;
    for (auto const& source : matches) {
        if (!source->authorized(clientAuthorization)) {
            unauthorized = true;
            continue;
        }
        auto const type = source->info->layers_.at(layerId)->type_;
        if (!foundAuthorized) {
            if (selected)
                *selected = source;
            result.status_ = RequestStatus::Success;
            result.layerType_ = type;
            result.partitionKind_ = source->info->layers_.at(layerId)->partitionKind_;
            foundAuthorized = true;
        }
        else if (result.layerType_ != type) {
            log().warn(
                "Conflicting layer types for {}::{} across data sources ({} vs {}).",
                mapId,
                layerId,
                static_cast<int>(result.layerType_),
                static_cast<int>(type));
        }
    }
    if (foundAuthorized) {
        return result;
    }
    if (!matches.empty() && unauthorized) {
        result.status_ = RequestStatus::Unauthorized;
        result.noDataSourceReason_ = NoDataSourceReason::None;
        return result;
    }

    result.status_ = RequestStatus::NoDataSource;
    result.noDataSourceReason_ = NoDataSourceReason::MissingMapOrLayer;
    if (dataSources_.empty()) {
        auto const configPath = DataSourceConfigService::get().getConfigFilePath();
        auto const configStats = DataSourceConfigService::get().getDataSourceConfigStats();
        if (!configPath) {
            result.noDataSourceReason_ = NoDataSourceReason::NoConfig;
        }
        else if (configStats.configured == 0) {
            result.noDataSourceReason_ = NoDataSourceReason::EmptySources;
        }
        else if (configStats.enabled == 0) {
            result.noDataSourceReason_ = NoDataSourceReason::AllSourcesDisabled;
        }
        else {
            std::shared_lock lock(catalogMutex_);
            if (dataSourceConstructionFailed_ > 0) {
                result.noDataSourceReason_ = NoDataSourceReason::DatasourceInitializationFailed;
            }
        }
    }
    return result;
}

bool Service::Impl::resetMapCache(
    std::string const& mapId,
    std::optional<ClientAuthorization> const& clientAuthorization)
{
    for (auto const& source : dataSources_.snapshot()) {
        if (source->info->isAddOn_ || source->info->mapId_ != mapId) {
            continue;
        }
        if (!source->authorized(clientAuthorization)) {
            continue;
        }
        scheduler_.invalidateMap(mapId);
        return true;
    }
    return false;
}

}  // namespace mapget
