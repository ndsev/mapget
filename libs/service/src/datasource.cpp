#include "datasource.h"
#include <algorithm>
#include <cctype>
#include <memory>
#include <stdexcept>
#include <chrono>
#include <vector>
#include "mapget/model/sourcedatalayer.h"
#include "mapget/model/info.h"

namespace mapget
{

void DataSource::setDisplayLabels(DataSourceLabels labels)
{
    displayLabels_ = std::move(labels);
}

DataSourceLabels const& DataSource::displayLabels() const
{
    return displayLabels_;
}

bool addAuthHeaderRegexMatchOption(
    AuthHeaderRegexMap& alternatives,
    std::string header,
    std::regex re)
{
    std::ranges::transform(
        header,
        header.begin(),
        [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
    return alternatives.emplace(
        std::move(header),
        std::move(re)).second;
}

bool authHeadersMatch(
    AuthHeaderRegexMap const& alternatives,
    AuthHeaders const& clientHeaders)
{
    if (alternatives.empty()) {
        return true;
    }

    for (auto const& [name, value] : clientHeaders) {
        auto normalizedName = name;
        std::ranges::transform(
            normalizedName,
            normalizedName.begin(),
            [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
        auto pattern = alternatives.find(normalizedName);
        if (pattern != alternatives.end() &&
            std::regex_match(value, pattern->second))
        {
            return true;
        }
    }
    return false;
}

PartitionLayer::Ptr DataSource::get(
    const MapPartitionKey& k,
    Cache::Ptr& cache,
    DataSourceInfo const& info,
    PartitionLayer::LoadStateCallback loadStateCallback,
    TileCancellationCheck const& isCancelled)
{
    if (isCancelled && isCancelled())
        throw TileLoadCancelled();
    auto layerInfo = info.getLayer(k.layerId_);
    if (!layerInfo)
        throw std::runtime_error("Layer info is null");

    auto result = PartitionLayer::Ptr{};

    auto start = std::chrono::steady_clock::now();
    switch (layerInfo->type_) {
    case mapget::LayerType::Features: {
        auto tileFeatureLayer = std::make_shared<PartitionFeatureLayer>(
            k.partitionId_,
            info.stringPoolId_,
            info.mapId_,
            info.getLayer(k.layerId_),
            cache->getStringPool(info.stringPoolId_));
        if (loadStateCallback) {
            tileFeatureLayer->setLoadStateCallback(loadStateCallback);
        }
        fill(tileFeatureLayer, isCancelled);
        result = tileFeatureLayer;
        break;
    }
    case mapget::LayerType::SourceData: {
        auto tileSourceDataLayer = std::make_shared<PartitionSourceDataLayer>(
            k.partitionId_,
            info.stringPoolId_,
            info.mapId_,
            info.getLayer(k.layerId_),
            cache->getStringPool(info.stringPoolId_));
        if (loadStateCallback) {
            tileSourceDataLayer->setLoadStateCallback(loadStateCallback);
        }
        fill(tileSourceDataLayer, isCancelled);
        result = tileSourceDataLayer;
        break;
    }
    default:
        break;
    }

    if (isCancelled && isCancelled())
        throw TileLoadCancelled();

    // Notify the tile how long it took to fill.
    if (result) {
        auto duration = std::chrono::steady_clock::now() - start;
        result->setInfo("Load+Convert/Total#ms", std::chrono::duration_cast<std::chrono::milliseconds>(duration).count());
    }
    return result;
}

void DataSource::fill(PartitionFeatureLayer::Ptr const& tile, TileCancellationCheck const& isCancelled)
{
    if (isCancelled && isCancelled())
        throw TileLoadCancelled();
    fill(tile);
    if (isCancelled && isCancelled())
        throw TileLoadCancelled();
}

void DataSource::fill(PartitionSourceDataLayer::Ptr const& tile, TileCancellationCheck const& isCancelled)
{
    if (isCancelled && isCancelled())
        throw TileLoadCancelled();
    fill(tile);
    if (isCancelled && isCancelled())
        throw TileLoadCancelled();
}

void DataSource::requireAuthHeaderRegexMatchOption(std::string header, std::regex re)
{
    addAuthHeaderRegexMatchOption(
        authHeaderAlternatives_,
        std::move(header),
        std::move(re));
}

void DataSource::requireAuthClaim(std::string pointer, std::string expected)
{
    if (pointer.empty())
        throw std::invalid_argument("An auth-claims key must be a nonempty JSON pointer.");
    auto [_, inserted] = requiredClaims_.emplace(nlohmann::json::json_pointer(pointer), std::move(expected));
    if (!inserted)
        throw std::invalid_argument("Duplicate auth-claims requirement.");
}

bool DataSource::isDataSourceAuthorized(ClientAuthorization const& authorization) const
{
    return authHeadersMatch(authHeaderAlternatives_, authorization.headers) &&
        authorization.matches(requiredClaims_);
}

StringId DataSource::cachedStringPoolOffset(const std::string& stringPoolId, Cache::Ptr const& cache)
{
    return cache->cachedStringPoolOffset(stringPoolId);
}

void DataSource::setTtl(std::optional<std::chrono::milliseconds> ttl)
{
    ttl_ = ttl;
}

std::optional<std::chrono::milliseconds> DataSource::ttl() const
{
    return ttl_;
}

void DataSource::setErrorTileTtl(std::optional<std::chrono::milliseconds> ttl)
{
    if (ttl && ttl->count() < 0)
        throw std::invalid_argument("Error tile TTL must not be negative.");
    errorTileTtl_ = ttl;
}

std::optional<std::chrono::milliseconds> DataSource::errorTileTtl() const
{
    return errorTileTtl_;
}

void DataSource::setEmptyTileTtl(std::optional<std::chrono::milliseconds> ttl)
{
    if (ttl && ttl->count() < 0)
        throw std::invalid_argument("Empty tile TTL must not be negative.");
    emptyTileTtl_ = ttl;
}

std::optional<std::chrono::milliseconds> DataSource::emptyTileTtl() const
{
    return emptyTileTtl_;
}

std::vector<LocateCandidate> DataSource::locate(
    LocateRequest const&)
{
    return {};
}

ObjectDiscoveryResult DataSource::discoverObjects(ObjectDiscoveryRequest const&)
{
    ObjectDiscoveryResult result;
    result.status_ = ObjectDiscoveryResult::Status::Unavailable;
    result.message_ = "Datasource does not provide object discovery.";
    return result;
}

std::optional<AttachmentResponse> DataSource::attachment(
    AttachmentRequest const&)
{
    return {};
}

std::optional<uint64_t> DataSource::estimatedRetainedMemoryBytes() const
{
    return std::nullopt;
}

}
