#include "info.h"
#include "display-labels.h"
#include <picosha2.h>
#include <bit>
#include "layerschema.h"
#include "mapget/log.h"
#include "mapschema.h"
#include "stream.h"

#include <tuple>
#include <limits>
#include <random>
#include <sstream>
#include <charconv>
#include <cctype>
#include <regex>
#include <set>

namespace mapget
{

namespace
{
std::optional<std::string> importedCaption(nlohmann::json const& metadata, char const* key)
{
    auto field = metadata.find(key);
    return field != metadata.end() && field->is_string() ?
        normalizedDisplayLabel(field->get_ref<std::string const&>()) :
        std::nullopt;
}
}  // namespace

MapFormat MapFormat::fromJson(nlohmann::json const& json)
{
    if (!json.is_object())
        throw std::invalid_argument("mapFormat must be an object.");
    if (json.contains("profiles"))
        throw std::invalid_argument("mapFormat uses subsystem name/version pairs, not profiles.");
    MapFormat result;
    result.name_ = json.value("name", std::string{});
    result.version_ = json.value("version", std::string{});
    if (auto it = json.find("subsystems"); it != json.end()) {
        // Accept the earlier single-version dictionary only as an ingestion form.
        // Canonical output preserves all distinct versions instead of overwriting by name.
        if (it->is_object()) {
            for (auto const& [name, version] : it->items()) {
                if (name.empty() || !version.is_string())
                    throw std::invalid_argument(
                        "Map subsystem names must be nonempty and versions must be strings.");
                result.subsystems_.emplace(name, version.get<std::string>());
            }
        }
        else if (it->is_array()) {
            for (auto const& entry : *it) {
                if (!entry.is_object() || entry.size() != 2 || !entry.contains("name") ||
                    !entry.contains("version") || !entry["name"].is_string() ||
                    !entry["version"].is_string() ||
                    entry["name"].get_ref<std::string const&>().empty())
                    throw std::invalid_argument(
                        "Each map subsystem must contain a nonempty name and a string version.");
                result.subsystems_
                    .emplace(entry["name"].get<std::string>(), entry["version"].get<std::string>());
            }
        }
        else
            throw std::invalid_argument("mapFormat.subsystems must contain name/version pairs.");
    }
    if (result.name_.empty() && (!result.version_.empty() || !result.subsystems_.empty()))
        throw std::invalid_argument("A versioned map format requires a name.");
    return result;
}

nlohmann::json MapFormat::toJson() const
{
    auto subsystems = nlohmann::json::array();
    for (auto const& [name, version] : subsystems_)
        subsystems.push_back({{"name", name}, {"version", version}});
    return {{"name", name_}, {"version", version_}, {"subsystems", std::move(subsystems)}};
}

namespace {

constexpr std::string_view kProtocolReservedIdentifierChars = ":/,~";

/** Returns whether a metadata version was left at its legacy aggregate default. */
[[nodiscard]] bool isDefaultVersion(Version const& version)
{
    return version.major_ == 0 && version.minor_ == 0 && version.patch_ == 0;
}

/** Stamps local in-process datasources with the current stream protocol when they did not set one. */
[[nodiscard]] Version effectiveDataSourceProtocolVersion(Version const& version)
{
    return isDefaultVersion(version) ? TileLayerStream::CurrentProtocolVersion : version;
}

/** Standardize missing-field errors across model metadata JSON parsers. */
auto missing_field(std::string const& error, std::string const& context) {
    return std::runtime_error(
        fmt::format("{}::fromJson(): `{}`", context, error));
}

template <class T, class... Args>
/** Parse a full string into a number and reject trailing characters. */
std::optional<T> from_chars(std::string_view s, Args... args)
{
    auto end = s.data() + s.size();
    T number;
    auto result = std::from_chars(s.data(), end, number, args...);
    if (result.ec != std::errc{} || result.ptr != end)
        return {};
    return number;
}

/** Check whether a character can participate in a percent escape. */
[[nodiscard]] bool isHexDigit(char ch)
{
    return std::isdigit(static_cast<unsigned char>(ch)) ||
           (ch >= 'a' && ch <= 'f') ||
           (ch >= 'A' && ch <= 'F');
}

/** Decode one hexadecimal digit used by identifier escaping. */
[[nodiscard]] uint8_t hexValue(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return static_cast<uint8_t>(ch - '0');
    }
    if (ch >= 'a' && ch <= 'f') {
        return static_cast<uint8_t>(10 + (ch - 'a'));
    }
    return static_cast<uint8_t>(10 + (ch - 'A'));
}

/** Return true when a character has structural meaning in a flattened identifier. */
[[nodiscard]] bool isReservedIdentifierCharacter(char ch, std::string_view extraReserved)
{
    return kProtocolReservedIdentifierChars.find(ch) != std::string_view::npos ||
           extraReserved.find(ch) != std::string_view::npos;
}

/** Return true when an identifier character is reserved and not explicitly allowed in this metadata context. */
[[nodiscard]] bool isForbiddenIdentifierCharacter(
    char ch,
    std::string_view extraReserved,
    std::string_view allowedReserved)
{
    return isReservedIdentifierCharacter(ch, extraReserved) &&
           allowedReserved.find(ch) == std::string_view::npos;
}

/** Render a character for validation diagnostics without losing control characters. */
[[nodiscard]] std::string printableCharacter(char ch)
{
    auto const uch = static_cast<unsigned char>(ch);
    if (std::isprint(uch)) {
        return fmt::format("'{}'", ch);
    }
    return fmt::format("'\\x{:02X}'", uch);
}

}

std::string mapNameFromUri(const std::string& uri)
{
    std::string result = uri;

    // Convert to lowercase
    std::transform(result.begin(), result.end(), result.begin(), ::tolower);

    // Replace special characters with dashes
    for (char& ch : result) {
        if (ch == ':' || ch == '\\' || ch == '/' || ch == '.') {
            ch = '-';
        }
    }

    // Merge successive dashes
    std::string::size_type pos;
    while ((pos = result.find("--")) != std::string::npos) {
        result.erase(pos, 1);
    }

    // Strip trailing "-openapi-json"
    const std::string suffix = "-openapi-json";
    if (result.size() >= suffix.size() && result.substr(result.size() - suffix.size()) == suffix) {
        result.resize(result.size() - suffix.size());
    }

    return result;
}

std::string generateNodeHexUuid()
{
    thread_local std::random_device rd;
    thread_local std::mt19937 rng(rd());
    std::stringstream ss;
    ss << std::hex;
    for (int i = 0; i < 4; ++i)
        ss << std::setw(4) << std::setfill('0') << (rng() & 0xFFFF);
    return ss.str();
}

std::string escapeIdentifierComponent(std::string_view input, std::string_view extraReserved)
{
    std::string result;
    result.reserve(input.size());
    for (char ch : input) {
        auto const uch = static_cast<unsigned char>(ch);
        if (ch == '%' || isReservedIdentifierCharacter(ch, extraReserved)) {
            // Percent escaping keeps delimiter-separated protocol strings
            // reversible without changing the underlying metadata value.
            fmt::format_to(std::back_inserter(result), FMT_STRING("%{:02X}"), uch);
        }
        else {
            result.push_back(ch);
        }
    }
    return result;
}

bool unescapeIdentifierComponent(std::string_view input, std::string& output, std::string* error)
{
    output.clear();
    output.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        char const ch = input[i];
        if (ch != '%') {
            output.push_back(ch);
            continue;
        }
        if (i + 2 >= input.size() || !isHexDigit(input[i + 1]) || !isHexDigit(input[i + 2])) {
            if (error) {
                *error = fmt::format("Malformed percent escape in identifier component '{}'.", input);
            }
            return false;
        }
        auto const decoded = static_cast<char>((hexValue(input[i + 1]) << 4U) | hexValue(input[i + 2]));
        output.push_back(decoded);
        i += 2;
    }
    return true;
}

void validateIdentifierName(
    std::string_view kind,
    std::string_view value,
    std::string_view extraReserved,
    std::string_view allowedReserved)
{
    for (char ch : value) {
        if (isForbiddenIdentifierCharacter(ch, extraReserved, allowedReserved)) {
            raise(fmt::format(
                "Invalid {} '{}': reserved character {} is not allowed.",
                kind,
                value,
                printableCharacter(ch)));
        }
    }
}

bool Version::isCompatible(const Version& other) const
{
    return other.major_ == major_ && other.minor_ == minor_;
}

std::string Version::toString() const
{
    return fmt::format("{}.{}.{}", major_, minor_, patch_);
}

bool Version::operator==(const Version& other) const
{
    return (
        std::tie(other.major_, other.minor_, other.patch_) ==
        std::tie(major_, minor_, patch_));
}

bool Version::operator<(const Version& other) const
{
    return (
        std::tie(other.major_, other.minor_, other.patch_) <
        std::tie(major_, minor_, patch_));
}

Version Version::fromJson(const nlohmann::json& j)
{
    try {
        return {
            j.at("major").get<uint16_t>(),
            j.at("minor").get<uint16_t>(),
            j.at("patch").get<uint16_t>()};
    }
    catch (nlohmann::json::out_of_range const& e) {
        throw missing_field(e.what(), "Version");
    }
}

nlohmann::json Version::toJson() const
{
    return nlohmann::json{{"major", major_}, {"minor", minor_}, {"patch", patch_}};
}

IdPart IdPart::fromJson(const nlohmann::json& j)
{
    try {
        auto idPart = j.at("partId").get<std::string>();
        validateIdentifierName("id-part label", idPart, ".");
        return {
            std::move(idPart),
            j.value("description", ""),
            j.value("datatype", IdPartDataType::I64),
            j.value("isSynthetic", false),
            j.value("isOptional", false)};
    }
    catch (nlohmann::json::out_of_range const& e) {
        throw missing_field(e.what(), "UniqueIdPart");
    }
}

nlohmann::json IdPart::toJson() const
{
    return nlohmann::json{
        {"partId", idPartLabel_},
        {"description", description_},
        {"datatype", datatype_},
        {"isSynthetic", isSynthetic_},
        {"isOptional", isOptional_}};
}

FeatureTypeInfo FeatureTypeInfo::fromJson(const nlohmann::json& j)
{
    try {
        std::vector<std::vector<IdPart>> idCompositions;
        for (auto& item : j.at("uniqueIdCompositions")) {
            std::vector<IdPart> idParts;
            for (auto& idPart : item) {
                idParts.push_back(IdPart::fromJson(idPart));
            }
            idCompositions.push_back(idParts);
        }

        auto name = j.at("name").get<std::string>();
        FeatureTypeInfo result{std::move(name), std::move(idCompositions)};
        result.validate();
        return result;
    }
    catch (nlohmann::json::out_of_range const& e) {
        throw missing_field(e.what(), "FeatureTypeInfo");
    }
}

void FeatureTypeInfo::validate() const
{
    validateIdentifierName("feature type name", name_, ".");
    if (name_.empty() || uniqueIdCompositions_.empty() || uniqueIdCompositions_.size() > 256)
        throw std::invalid_argument("Feature identity requires a name and 1..256 ID compositions.");
    for (auto const& composition : uniqueIdCompositions_) {
        if (composition.size() > 16)
            throw std::invalid_argument("Feature ID composition exceeds 16 parts: " + name_);
        std::set<std::string_view> names;
        for (auto const& part : composition) {
            validateIdentifierName("id-part label", part.idPartLabel_, ".");
            if (part.idPartLabel_.empty() || !names.insert(part.idPartLabel_).second ||
                unsigned(part.datatype_) > unsigned(IdPartDataType::STR))
                throw std::invalid_argument("Invalid or duplicate feature ID part: " + name_);
        }
    }
}

bool FeatureTypeInfo::sameIdentity(FeatureTypeInfo const& other) const
{
    return name_ == other.name_ &&
        std::ranges::equal(
               uniqueIdCompositions_,
               other.uniqueIdCompositions_,
               [](auto const& left, auto const& right)
               {
                   return std::ranges::equal(
                       left,
                       right,
                       [](IdPart const& a, IdPart const& b)
                       {
                           return a.idPartLabel_ == b.idPartLabel_ && a.datatype_ == b.datatype_ &&
                               a.isSynthetic_ == b.isSynthetic_ && a.isOptional_ == b.isOptional_;
                       });
               });
}

nlohmann::json FeatureTypeInfo::toJson() const
{
    std::vector<nlohmann::json> idCompositions;
    for (auto& item : uniqueIdCompositions_) {
        auto idParts = nlohmann::json::array();
        for (auto& part : item) {
            idParts.push_back(part.toJson());
        }
        idCompositions.push_back(idParts);
    }

    return nlohmann::json{{"name", name_}, {"uniqueIdCompositions", idCompositions}};
}

SpatialExtent SpatialExtent::fromJson(nlohmann::json const& json)
{
    // std::array conversion otherwise ignores trailing values, accepting malformed extents.
    auto const& bounds = json.at("bounds");
    if (!bounds.is_array() || bounds.size() != 4)
        throw std::invalid_argument("Spatial extent bounds need exactly four coordinates");
    auto ring = [](nlohmann::json const& value) {
        if (!value.is_array()) throw std::invalid_argument("Spatial extent ring must be an array");
        for (auto const& position : value)
            if (!position.is_array() || position.size() != 2)
                throw std::invalid_argument("Spatial extent position needs exactly two coordinates");
    };
    if (json.contains("exterior")) ring(json.at("exterior"));
    if (json.contains("holes")) {
        if (!json.at("holes").is_array()) throw std::invalid_argument("Spatial extent holes must be an array");
        for (auto const& hole : json.at("holes")) ring(hole);
    }
    SpatialExtent result{json.at("bounds").get<std::array<double, 4>>()};
    if (json.contains("exterior"))
        result.exterior_ = json.at("exterior").get<std::vector<std::array<double, 2>>>();
    if (json.contains("holes"))
        result.holes_ = json.at("holes").get<std::vector<std::vector<std::array<double, 2>>>>();
    return result;
}

nlohmann::json SpatialExtent::toJson() const
{
    nlohmann::json result{{"bounds", bounds_}};
    if (exterior_) result["exterior"] = *exterior_;
    if (!holes_.empty()) result["holes"] = holes_;
    return result;
}

namespace
{
uint64_t maskCells(Coverage const& c)
{
    if (!c.min_.isValid() || !c.max_.isValid() || c.min_.level() != c.max_.level() ||
        c.min_.x() > c.max_.x() || c.min_.y() > c.max_.y())
        throw std::invalid_argument("Invalid bounds for packed coverage mask.");
    return (uint64_t(c.max_.x()) - c.min_.x() + 1) * (uint64_t(c.max_.y()) - c.min_.y() + 1);
}

void readMask(Coverage& c, nlohmann::json const& json)
{
    if (json.contains("filled"))
        throw std::invalid_argument("Duplicate coverage mask.");
    auto const cells = maskCells(c);
    auto const& hex = json.at("filledBits").get_ref<std::string const&>();
    if (hex.size() != 2 * ((cells + 7) / 8))
        throw std::invalid_argument("Packed coverage mask length does not match bounds.");
    auto nibble = [](char ch) -> unsigned
    {
        if (ch >= '0' && ch <= '9')
            return ch - '0';
        if (ch >= 'a' && ch <= 'f')
            return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F')
            return ch - 'A' + 10;
        throw std::invalid_argument("Invalid hexadecimal coverage mask.");
    };
    c.filled_.reserve(cells);
    for (size_t i = 0; i < hex.size(); i += 2) {
        auto byte = (nibble(hex[i]) << 4) | nibble(hex[i + 1]);
        for (size_t b = 0; b < 8 && c.filled_.size() < cells; ++b, byte >>= 1)
            c.filled_.push_back(byte & 1);
        if (byte)
            throw std::invalid_argument("Nonzero coverage mask padding.");
    }
}

nlohmann::json compactCoverage(Coverage const& c)
{
    if (c.min_ == c.max_ && c.filled_.empty())
        return c.min_.value();
    nlohmann::json out{{"min", c.min_.value()}, {"max", c.max_.value()}};
    if (c.filled_.empty())
        return out;
    // Keep malformed producer metadata inspectable, with the original mask length.
    if (!c.min_.isValid() || !c.max_.isValid() || c.min_.level() != c.max_.level() ||
        c.min_.x() > c.max_.x() || c.min_.y() > c.max_.y() || c.filled_.size() != maskCells(c))
        return c.toJson();
    static constexpr std::string_view digits{"0123456789abcdef"};
    std::string hex;
    hex.reserve(2 * ((c.filled_.size() + 7) / 8));
    for (size_t i = 0; i < c.filled_.size(); i += 8) {
        unsigned byte = 0;
        for (size_t b = 0; b < 8 && i + b < c.filled_.size(); ++b)
            if (c.filled_[i + b])
                byte |= 1U << b;
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    out["filledBits"] = std::move(hex);
    return out;
}
}  // namespace
Coverage Coverage::fromJson(const nlohmann::json& j)
{
    // nlohmann numeric conversions narrow unchecked. Reject before conversion so
    // malformed metadata cannot become an authoritative, unrelated tile range.
    auto packed = [](nlohmann::json const& value) -> int32_t {
        if (!value.is_number_integer() ||
            (value.is_number_unsigned() && value.get<uint64_t>() > uint64_t(std::numeric_limits<int32_t>::max())) ||
            (!value.is_number_unsigned() && (value.get<int64_t>() < std::numeric_limits<int32_t>::min() ||
                value.get<int64_t>() > std::numeric_limits<int32_t>::max())))
            throw std::invalid_argument("Coverage tile ID must be a signed 32-bit integer");
        return value.get<int32_t>();
    };
    try {
        if (j.is_number_integer() || j.is_number_unsigned()) {
            // A bare integer is shorthand for a single covered packed tile.
            auto tileId = packed(j);
            return {
                TileId::fromValue(tileId),
                TileId::fromValue(tileId),
                std::vector<bool>()
            };
        }
        Coverage result{
            TileId::fromValue(packed(j.at("min"))),
            TileId::fromValue(packed(j.at("max")))};
        if (j.contains("filledBits"))
            readMask(result, j);
        else
            result.filled_ = j.value("filled", std::vector<bool>{});
        return result;
    }
    catch (nlohmann::json::out_of_range const& e) {
        throw missing_field(e.what(), "Coverage");
    }
}

nlohmann::json Coverage::toJson() const
{
    if (min_ == max_ && filled_.empty())
        return min_.value();
    return nlohmann::json{{"min", min_.value()}, {"max", max_.value()}, {"filled", filled_}};
}

std::shared_ptr<LayerInfo> LayerInfo::fromJson(
    const nlohmann::json& j,
    std::string const& layerId,
    std::shared_ptr<MapSchema> const& schemaBuilder)
{
    auto result = fromJsonMetadata(j, layerId);
    std::vector<FeatureTypeInfo> featureTypes;
    for (auto const& item : j.value("featureTypes", nlohmann::json::array()))
        featureTypes.push_back(FeatureTypeInfo::fromJson(item));
    auto owner = schemaBuilder ? schemaBuilder : std::make_shared<MapSchema>();
    // Standalone legacy layers, including untyped SourceData, still need an installed
    // open contract. Canonical catalog parsing uses fromJsonMetadata() instead.
    (void)owner->importLayer(
        result->layerId_,
        result->type_,
        j.value("featureModelSchema", nlohmann::json{}),
        featureTypes);
    if (!schemaBuilder) {
        owner->finalize();
        result->schemaOwner_ = std::move(owner);
    }
    return result;
}

namespace
{
void readCoverageGeometry(CoverageGeometry& geometry, nlohmann::json const& j)
{
    if (!j.is_object())
        throw std::invalid_argument("Coverage domain must be an object.");
    if (j.contains("coverageComplete"))
        geometry.coverageComplete_ = j.at("coverageComplete").get<bool>();
    if (j.contains("coverage")) {
        if (!j.at("coverage").is_array())
            throw std::invalid_argument("coverage must be an array.");
        for (auto const& item : j.at("coverage"))
            geometry.coverage_.push_back(Coverage::fromJson(item));
    }
    if (j.contains("spatialExtent")) {
        if (!j.at("spatialExtent").is_array())
            throw std::invalid_argument("spatialExtent must be an array.");
        geometry.spatialExtent_.emplace();
        for (auto const& extent : j.at("spatialExtent"))
            geometry.spatialExtent_->push_back(SpatialExtent::fromJson(extent));
    }
    if (j.contains("coverageByLevel")) {
        auto const& domains = j.at("coverageByLevel");
        if (!domains.is_object())
            throw std::invalid_argument("coverageByLevel must be an object.");
        geometry.coverageByLevel_.emplace();
        for (auto const& [key, value] : domains.items()) {
            auto level = std::stoi(key);
            if (level < 0 || level > 15 || std::to_string(level) != key)
                throw std::invalid_argument("coverageByLevel keys must be levels in 0..15.");
            auto& domain = geometry.coverageByLevel_->operator[](level);
            domain.complete_ = value.value("complete", false);
            auto const& cells = value.at("coverage");
            if (!cells.is_array())
                throw std::invalid_argument("Level coverage must be an array.");
            for (auto const& cell : cells)
                domain.coverage_.push_back(Coverage::fromJson(cell));
        }
    }
}

void writeCoverageGeometry(nlohmann::json& out, CoverageGeometry const& geometry, bool compact)
{
    auto ranges = [compact](std::vector<Coverage> const& entries)
    {
        auto cells = nlohmann::json::array();
        for (auto const& c : entries)
            cells.push_back(compact ? compactCoverage(c) : c.toJson());
        return cells;
    };
    out["coverage"] = ranges(geometry.coverage_);
    if (geometry.coverageComplete_)
        out["coverageComplete"] = *geometry.coverageComplete_;
    if (geometry.coverageByLevel_) {
        auto& levels = out["coverageByLevel"] = nlohmann::json::object();
        for (auto const& [level, domain] : *geometry.coverageByLevel_) {
            levels[std::to_string(level)] = {
                {"complete", domain.complete_},
                {"coverage", ranges(domain.coverage_)}};
        }
    }
    if (geometry.spatialExtent_) {
        auto& extents = out["spatialExtent"] = nlohmann::json::array();
        for (auto const& extent : *geometry.spatialExtent_)
            extents.push_back(extent.toJson());
    }
}

std::vector<std::shared_ptr<const CoverageDomain>> readCoverageDomains(nlohmann::json const& source)
{
    std::vector<std::shared_ptr<const CoverageDomain>> domains;
    auto table = source.find("coverageDomains");
    if (table != source.end() && table->is_array()) {
        domains.reserve(table->size());
        for (auto const& row : *table) {
            auto domain = std::make_shared<CoverageDomain>();
            try {
                readCoverageGeometry(*domain, row);
            }
            catch (std::exception const& error) {
                log().warn("Invalid shared coverage domain {}: {}", domains.size(), error.what());
                domain.reset();
            }
            domains.push_back(std::move(domain));
        }
    }
    return domains;
}
}  // namespace
std::shared_ptr<LayerInfo>
LayerInfo::fromJsonMetadata(nlohmann::json const& j, std::string const& layerId)
{
    try {
        const auto type = j.value("type", LayerType::Features);

        auto result = std::make_shared<LayerInfo>();
        result->layerId_ = j.value("layerId", layerId);
        result->layerLabel_ = importedCaption(j, "layerLabel");
        result->type_ = type;
        auto kind = j.value("partitionKind", std::string("tile"));
        if (kind != "tile" && kind != "object")
            throw std::invalid_argument("Unknown layer partitionKind.");
        result->partitionKind_ = kind == "object" ? PartitionKind::Object : PartitionKind::Tile;
        if (j.contains("tileAssociationLevel")) {
            auto const& level = j.at("tileAssociationLevel");
            if (!level.is_number_integer() || level < 0 || level > 15)
                throw std::invalid_argument("tileAssociationLevel must be an integer in 0..15.");
            result->tileAssociationLevel_ = level.get<int>();
        }
        result->zoomLevels_ = j.value("zoomLevels", std::vector<int>());
        result->zoomLevelsKnown_ = j.contains("zoomLevels") &&
            j.value("zoomLevelsKnown", !result->zoomLevels_.empty());
        // Optional coverage must never make otherwise usable payloads inaccessible.
        try {
            result->serviceMetadata_ = j.value("serviceMetadata", false);
            readCoverageGeometry(*result, j);
        }
        catch (std::exception const& error) {
            result->coverageComplete_ = false;
            result->spatialExtent_.reset();
            result->coverageByLevel_.reset();
            log().warn("Invalid optional coverage for layer {}: {}", result->layerId_, error.what());
        }
        result->canRead_ = j.value("canRead", true);
        result->canWrite_ = j.value("canWrite", false);
        if (j.contains("defaultVisible")) result->defaultVisible_ = j.at("defaultVisible").get<bool>();
        result->version_ = Version::fromJson(j.value("version", Version().toJson()));
        result->validateIdentifiers();
        return result;
    }
    catch (nlohmann::json::out_of_range const& e) {
        throw missing_field(e.what(), "LayerInfo");
    }
}

nlohmann::json LayerInfo::toJson() const
{
    return toJson(std::nullopt);
}

nlohmann::json LayerInfo::toJson(std::optional<size_t> domainIndex) const
{
    auto result = nlohmann::json{
        {"layerId", layerId_},
        {"type", type_},
        {"canRead", canRead_},
        {"canWrite", canWrite_},
        {"version", version_.toJson()}};

    result["partitionKind"] = partitionKind_ == PartitionKind::Object ? "object" : "tile";
    if (tileAssociationLevel_)
        result["tileAssociationLevel"] = *tileAssociationLevel_;
    if (defaultVisible_)
        result["defaultVisible"] = *defaultVisible_;
    if (layerLabel_) result["layerLabel"] = *layerLabel_;
    if (!zoomLevels_.empty() || zoomLevelsKnown_)
        result["zoomLevels"] = zoomLevels_;
    if (zoomLevelsKnown_ != !zoomLevels_.empty())
        result["zoomLevelsKnown"] = zoomLevelsKnown_;
    if (serviceMetadata_) result["serviceMetadata"] = true;
    if (domainIndex) {
        result["coverageDomain"] = *domainIndex;
        // Old readers retain the producer's coarse overview and never mistake it for exact
        // coverage.
        auto& legacy = result["coverage"] = nlohmann::json::array();
        for (auto const& range : coverage_)
            legacy.push_back(range.toJson());
        if (coverageComplete_ == false)
            result["coverageComplete"] = false;
    }
    else {
        writeCoverageGeometry(result, coverageGeometry(), false);
        if (coverageDomain_ && coverageComplete_ == false) {
            result["coverageComplete"] = false;
            if (auto levels = result.find("coverageByLevel"); levels != result.end())
                for (auto& level : *levels)
                    level["complete"] = false;
        }
    }
    return result;
}

namespace
{
void addCoverageMemory(MemoryUsageBreakdown& result, CoverageGeometry const& geometry)
{
    result.add("coverage", vectorMemoryUsage(geometry.coverage_));
    for (auto const& coverage : geometry.coverage_) {
        auto const logicalBytes = (coverage.filled_.size() + 7) / 8;
        auto const allocatedBytes = (coverage.filled_.capacity() + 7) / 8;
        result.add("coverage-bits", {logicalBytes, allocatedBytes});
    }
    if (geometry.coverageByLevel_) {
        auto bytes = geometry.coverageByLevel_->size() *
            (sizeof(std::map<int, LevelCoverage>::value_type) + 3 * sizeof(void*));
        result.add("coverage-levels", {bytes, bytes});
        for (auto const& [level, domain] : *geometry.coverageByLevel_) {
            result.add("level-coverage", vectorMemoryUsage(domain.coverage_));
            for (auto const& coverage : domain.coverage_) {
                result.add("coverage-bits", {(coverage.filled_.size() + 7) / 8,
                    (coverage.filled_.capacity() + 7) / 8});
            }
        }
    }
    if (geometry.spatialExtent_) {
        result.add("spatial-extents", vectorMemoryUsage(*geometry.spatialExtent_));
        for (auto const& extent : *geometry.spatialExtent_) {
            if (extent.exterior_) result.add("spatial-rings", vectorMemoryUsage(*extent.exterior_));
            result.add("spatial-holes", vectorMemoryUsage(extent.holes_));
            for (auto const& hole : extent.holes_)
                result.add("spatial-rings", vectorMemoryUsage(hole));
        }
    }
}
}  // namespace
MemoryUsageBreakdown LayerInfo::memoryUsage() const
{
    MemoryUsageBreakdown result;
    result.add("object", {sizeof(LayerInfo), sizeof(LayerInfo)});
    result.add("layer-id", stringMemoryUsage(layerId_));
    if (layerLabel_)
        result.add("layer-label", stringMemoryUsage(*layerLabel_));
    result.add("zoom-levels", vectorMemoryUsage(zoomLevels_));
    addCoverageMemory(result, *this);
    // The service accounts unique MapSchema owners once, not once for each layer/source.
    return result;
}

simfil::model_ptr<LayerSchema> LayerInfo::layerSchema() const
{
    return schemaOwner_ ? schemaOwner_->layer(layerId_) : simfil::model_ptr<LayerSchema>{};
}

std::shared_ptr<MapSchema const> LayerInfo::schemaOwner() const
{
    return schemaOwner_;
}

bool LayerInfo::acceptsPartition(PartitionId partition) const
{
    if (partition.kind() != partitionKind_)
        return false;
    return partition.kind() != PartitionKind::Tile || partition.value() != 0 ||
        (type_ == LayerType::SourceData && (serviceMetadata_ || layerId_.starts_with("Metadata-")));
}

void LayerInfo::validateIdentifiers() const
{
    if (partitionKind_ != PartitionKind::Tile && partitionKind_ != PartitionKind::Object)
        throw std::invalid_argument("Unknown layer partition kind.");
    if (partitionKind_ == PartitionKind::Object &&
        (!tileAssociationLevel_ || *tileAssociationLevel_ < 0 || *tileAssociationLevel_ > 15))
        throw std::invalid_argument("Object layer requires tileAssociationLevel in 0..15.");
    if (partitionKind_ == PartitionKind::Tile && tileAssociationLevel_)
        throw std::invalid_argument("Tile layers do not have an object association level.");
    validateIdentifierName("layer id", layerId_);
}

FeatureIdentity LayerInfo::getTypeInfo(const std::string_view& sv, bool throwIfMissing) const
{
    if (!schemaOwner_)
        throw std::logic_error("Layer metadata has no installed MapSchema: " + layerId_);
    return schemaOwner_->getTypeInfo(sv, throwIfMissing);
}

std::optional<uint8_t> LayerInfo::matchingFeatureIdCompositionIndex(
    const std::string_view& typeId,
    KeyValueViewPairs const& featureIdParts,
    bool validateForNewFeature) const
{
    auto typeInfo = getTypeInfo(typeId);
    if (validateForNewFeature && !layerSchema()->producesFeatureType(typeId))
        return std::nullopt;

    return typeInfo.matchingCompositionIndex(
        featureIdParts,
        validateForNewFeature ?
            FeatureIdentity::MatchMode::PrimaryOnly :
            FeatureIdentity::MatchMode::AnyComposition);
}

bool LayerInfo::validFeatureId(
    const std::string_view& typeId,
    KeyValueViewPairs const& featureIdParts,
    bool validateForNewFeature) const
{
    return matchingFeatureIdCompositionIndex(typeId, featureIdParts, validateForNewFeature).has_value();
}

std::shared_ptr<LayerInfo> DataSourceInfo::getLayer(std::string const& layerId, bool throwIfMissing) const
{
    auto it = layers_.find(layerId);
    if (it != layers_.end())
        return it->second;
    if (throwIfMissing) {
        raise(
            fmt::format("Could not find layer '{}' in map '{}'", layerId, mapId_)
        );
    }
    return {};
}

DataSourceInfo DataSourceInfo::fromJson(const nlohmann::json& j, SchemaResolveFun const& schemas)
{
    try {
        auto format = MapFormat::fromJson(j.value("mapFormat", nlohmann::json::object()));
        auto schemaId = j.value("schemaId", std::string{});
        // Hash only schema-producing inputs. Runtime names, credentials, coverage and
        // dictionary identity must neither duplicate graphs nor enter a cache key.
        picosha2::hash256_one_by_one hash;
        auto hashValue = [&](nlohmann::json const& value)
        {
            auto bytes = value.dump();
            hash.process(bytes.begin(), bytes.end());
            const char separator = '\0';
            hash.process(&separator, &separator + 1);
        };
        if (schemaId.empty())
            hashValue(format.toJson());
        std::unordered_map<std::string, std::shared_ptr<LayerInfo>> layers;
        auto domains = readCoverageDomains(j);
        for (auto& item : j.at("layers").items()) {
            validateIdentifierName("layer id", item.key());
            if (!schemaId.empty() &&
                (item.value().contains("featureTypes") ||
                 item.value().contains("featureModelSchema")))
                throw std::invalid_argument(
                    "Schema references and inline legacy declarations must not be mixed.");
            layers[item.key()] = LayerInfo::fromJsonMetadata(item.value(), item.key());
            if (auto ref = item.value().find("coverageDomain"); ref != item.value().end()) {
                auto& layer = *layers.at(item.key());
                if (ref->is_number_integer() && *ref >= 0 && ref->get<uint64_t>() < domains.size())
                    layer.coverageDomain_ = domains[ref->get<size_t>()];
                if (!layer.coverageDomain_) {
                    layer.coverageComplete_ = false;
                    layer.spatialExtent_.reset();
                    layer.coverageByLevel_.reset();
                    log().warn(
                        "Unresolved coverage domain for layer {}; treating coverage as a hint.",
                        item.key());
                }
            }
            if (schemaId.empty()) {
                hashValue(item.key());
                hashValue(item.value().value("type", LayerType::Features));
                hashValue(item.value().value("featureTypes", nlohmann::json::array()));
                hashValue(item.value().value("featureModelSchema", nlohmann::json{}));
            }
            if (layers[item.key()]->layerId_ != item.key())
                throw std::invalid_argument("Layer metadata key and layerId must agree.");
        }

        std::string stringPoolId;
        if (j.contains("stringPoolId"))
            stringPoolId = j.at("stringPoolId").get<std::string>();
        else
            // Datasource metadata may omit a stable node id for ad-hoc JSON
            // sources, so synthesize one to keep string-pool ownership valid.
            stringPoolId = generateNodeHexUuid();

        DataSourceInfo result;
        result.stringPoolId_ = std::move(stringPoolId);
        result.mapId_ = j.at("mapId").get<std::string>();
        result.mapLabel_ = importedCaption(j, "mapLabel");
        result.layers_ = std::move(layers);
        result.maxParallelJobs_ = j.value("maxParallelJobs", 8);
        result.isAddOn_ = j.value("addOn", false);
        result.extraJsonAttachment_ = j.value("extraJsonAttachment", nlohmann::json::object());
        result.protocolVersion_ = Version::fromJson(
            j.value("protocolVersion", TileLayerStream::CurrentProtocolVersion.toJson()));
        result.mapFormat_ = std::move(format);
        result.schemaId_ = std::move(schemaId);
        if (result.schemaId_.empty()) {
            hash.finish();
            auto cacheKey = "mapget-legacy:" + picosha2::get_hash_hex_string(hash);
            // This synchronous import has no cancellation callback: j remains alive
            // until the shared builder completes, including when construction fails.
            auto schema = MapSchema::getOrBuild(
                std::move(cacheKey),
                [&j, format = result.mapFormat_]
                {
                    auto owner = std::make_shared<MapSchema>(format);
                    for (auto const& [name, layer] : j.at("layers").items())
                        (void)LayerInfo::fromJson(layer, name, owner);
                    owner->finalize();
                    return owner;
                });
            result.setMapSchema(std::move(schema));
        }
        else if (schemas) {
            auto schema = schemas(result.schemaId_);
            if (!schema)
                throw std::invalid_argument("Schema is not installed: " + result.schemaId_);
            result.setMapSchema(std::move(schema));
        }
        result.validateIdentifiers();
        return result;
    }
    catch (nlohmann::json::out_of_range const& e) {
        throw missing_field(e.what(), "DataSourceInfo");
    }
}

nlohmann::json DataSourceInfo::toJson() const
{
    auto layersJson = nlohmann::json::object();
    auto domains = nlohmann::json::array();
    std::map<CoverageDomain const*, size_t> indices;
    // Stable technical layer order gives the table stable reference numbers.
    std::map<std::string_view, LayerInfo const*> ordered;
    for (auto const& [name, layer] : layers_)
        ordered.emplace(name, layer.get());
    for (auto const& [name, layer] : ordered) {
        std::optional<size_t> index;
        if (auto domain = layer->coverageDomain_.get()) {
            auto [entry, inserted] = indices.try_emplace(domain, domains.size());
            index = entry->second;
            if (inserted) {
                auto row = nlohmann::json::object();
                writeCoverageGeometry(row, *domain, true);
                domains.push_back(std::move(row));
            }
        }
        layersJson[std::string(name)] = layer->toJson(index);
    }

    auto result = nlohmann::json{
        {"stringPoolId", stringPoolId_},
        {"mapId", mapId_},
        {"layers", std::move(layersJson)},
        {"maxParallelJobs", maxParallelJobs_},
        {"addOn", isAddOn_},
        {"mapFormat", mapFormat_.toJson()},
        {"schemaId", schemaId_},
        {"extraJsonAttachment", extraJsonAttachment_},
        {"protocolVersion", effectiveDataSourceProtocolVersion(protocolVersion_).toJson()}};
    if (!domains.empty())
        result["coverageDomains"] = std::move(domains);
    if (mapLabel_) result["mapLabel"] = *mapLabel_;
    return result;
}

void DataSourceInfo::setMapSchema(std::shared_ptr<MapSchema const> schema)
{
    if (!schema || !schema->finalized())
        throw std::invalid_argument("DataSourceInfo requires a finalized MapSchema.");
    if (!schemaId_.empty() && schemaId_ != schema->schemaId())
        throw std::invalid_argument("MapSchema identity does not match the advertised schemaId.");
    if (mapFormat_ != MapFormat{} && mapFormat_ != schema->format())
        throw std::invalid_argument("MapSchema format does not match the advertised mapFormat.");

    // Build privately so one bad layer cannot leave half the source rebound, nor mutate
    // LayerInfos still held by a previous published source incarnation.
    decltype(layers_) boundLayers;
    boundLayers.reserve(layers_.size());
    for (auto const& [name, metadata] : layers_) {
        auto layer = schema->layer(name);
        if (!metadata || metadata->layerId_ != name || !layer || layer->name() != name ||
            layer->layerType() != metadata->type_)
            throw std::invalid_argument("MapSchema has no matching layer contract: " + name);
        auto bound = std::make_shared<LayerInfo>(*metadata);
        bound->schemaOwner_ = schema;
        bound->validateIdentifiers();
        boundLayers.emplace(name, std::move(bound));
    }
    auto format = schema->format();
    std::string id(schema->schemaId());
    layers_ = std::move(boundLayers);
    mapFormat_ = std::move(format);
    schemaId_ = std::move(id);
    mapSchema_ = std::move(schema);
}

void DataSourceInfo::validateSchema() const
{
    if (!mapSchema_ || !mapSchema_->finalized() || schemaId_ != mapSchema_->schemaId() ||
        mapFormat_ != mapSchema_->format())
        throw std::invalid_argument("Datasource has no complete matching MapSchema: " + mapId_);
    for (auto const& [name, layer] : layers_) {
        auto definition = mapSchema_->layer(name);
        if (!layer || layer->layerId_ != name || layer->schemaOwner_ != mapSchema_ || !definition ||
            definition->layerType() != layer->type_)
            throw std::invalid_argument(
                "Datasource has an incomplete layer schema binding: " + name);
    }
}

MemoryUsageBreakdown DataSourceInfo::memoryUsage(bool includePreparedCoverage) const
{
    MemoryUsageBreakdown result;
    result.add("object", {sizeof(DataSourceInfo), sizeof(DataSourceInfo)});
    result.add("string-pool-id", stringMemoryUsage(stringPoolId_));
    result.add("map-id", stringMemoryUsage(mapId_));
    if (mapLabel_) result.add("map-label", stringMemoryUsage(*mapLabel_));
    result.add("schema-id", stringMemoryUsage(schemaId_));
    result.add("format", stringMemoryUsage(mapFormat_.name_));
    result.add("format", stringMemoryUsage(mapFormat_.version_));
    result.add(
        "format",
        {mapFormat_.subsystems_.size() * sizeof(decltype(mapFormat_.subsystems_)::value_type),
         mapFormat_.subsystems_.size() *
             (sizeof(decltype(mapFormat_.subsystems_)::value_type) + 3 * sizeof(void*))});
    for (auto const& [name, version] : mapFormat_.subsystems_) {
        result.add("format", stringMemoryUsage(name));
        result.add("format", stringMemoryUsage(version));
    }
    result.add("layers-index", {
        layers_.size() * sizeof(decltype(layers_)::value_type),
        layers_.bucket_count() * sizeof(void*) +
            layers_.size() * (sizeof(decltype(layers_)::value_type) + 2 * sizeof(void*)),
    });
    std::set<CoverageDomain const*> countedDomains;
    for (auto const& [layerId, layer] : layers_) {
        result.add("layer-index-keys", stringMemoryUsage(layerId));
        if (layer && layer->coverageDomain_ &&
            countedDomains.insert(layer->coverageDomain_.get()).second)
        {
            result.add("coverage-domain", {sizeof(CoverageDomain), sizeof(CoverageDomain)});
            addCoverageMemory(result, *layer->coverageDomain_);
            if (includePreparedCoverage) {
                auto bytes = layer->coverageDomain_->preparedMemoryBytes();
                result.add("prepared-coverage", {bytes, bytes});
            }
        }
        if (layer) {
            result.merge("layer." + layerId, layer->memoryUsage());
        }
    }
    result.add("extra-json", jsonMemoryUsage(extraJsonAttachment_));
    return result;
}

void DataSourceInfo::validateIdentifiers() const
{
    validateIdentifierName("map id", mapId_, {}, "/");
    for (auto const& [layerId, layerInfo] : layers_) {
        validateIdentifierName("layer id", layerId);
        if (!layerInfo || layerInfo->layerId_ != layerId)
            throw std::invalid_argument("Datasource layer key and metadata must agree: " + layerId);
        layerInfo->validateIdentifiers();
    }
}

KeyValueViewPairs castToKeyValueView(const KeyValuePairs& kvp)
{
    KeyValueViewPairs kvpView;
    for (auto const& [k, v] : kvp) {
        std::visit([&kvpView, &k](auto&& vv){
            if constexpr (std::is_same_v<std::decay_t<decltype(vv)>, std::string>)
               kvpView.emplace_back(k, std::string_view(vv));
            else
               kvpView.emplace_back(k, vv);
        }, v);
    }
    return kvpView;
}

KeyValuePairs castToKeyValue(const KeyValueViewPairs& kvpView)
{
    KeyValuePairs kvp;
    for (auto const& [k, v] : kvpView) {
        std::visit([&kvp, &k](auto&& vv){
            if constexpr (std::is_same_v<std::decay_t<decltype(vv)>, std::string_view>)
                kvp.emplace_back(k, std::string(vv));
            else
                kvp.emplace_back(k, vv);
        }, v);
    }
    return kvp;
}

KeyValueViewPairs castToKeyValueView(const KeyValuePairVec& kvp)
{
    KeyValueViewPairs kvpView;
    for (auto const& [k, v] : kvp) {
        std::visit([&kvpView, &k](auto&& vv){
            if constexpr (std::is_same_v<std::decay_t<decltype(vv)>, std::string>)
               kvpView.emplace_back(k, std::string_view(vv));
            else
               kvpView.emplace_back(k, vv);
        }, v);
    }
    return kvpView;
}

}
