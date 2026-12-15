// Copyright (c) Navigation Data Standard e.V. - See "LICENSE" file.

#include "interactive-window.h"
#include "tiles-request-json.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mapget::detail
{
namespace
{
constexpr size_t ReplacementOverlap = 3;  // installed, reconciling, and waiting
constexpr size_t SmallWindow = 8;
constexpr size_t BytesPerCredit = 4096;
constexpr size_t MaxWindowCredits = std::max(
    InteractiveWindowBudget::MaxPartitions,
    (InteractiveWindowBudget::MaxBytes + BytesPerCredit - 1) / BytesPerCredit);
constexpr size_t MaxAccountCredits = 8 * MaxWindowCredits;
}  // namespace

std::optional<size_t>
InteractiveWindowBudget::requiredCredits(nlohmann::json const& envelope, size_t wireBytes)
{
    auto const requests = envelope.find("requests");
    if (requests == envelope.end() || !requests->is_array())
        throw std::invalid_argument("Missing or invalid 'requests' array");

    if (requests->empty())
        return 0;
    if (wireBytes > MaxBytes || requests->size() > MaxPartitions)
        return std::nullopt;
    size_t bytes = wireBytes;
    size_t partitions = 0;

    for (auto const& group : *requests) {
        auto const ids = group.find(group.contains("partitions") ? "partitions" : "tileIds");
        size_t const slots = ids != group.end() && ids->is_array() ?
            std::max<size_t>(1, ids->size()) :
            1;
        if (slots > MaxPartitions - partitions)
            return std::nullopt;
        partitions += slots;

        // The frame already pays for the first copy of a name. Charge the remaining
        // copies here because every expanded output key carries the same identity.
        for (auto name : {"mapId", "layerId", "filterId"}) {
            auto const& owner = group.contains(name) ? group : envelope;
            auto const value = owner.find(name);
            if (value != owner.end() && value->is_string()) {
                auto const length = value->get_ref<std::string const&>().size();
                if (length && slots - 1 > (MaxBytes - bytes) / length)
                    return std::nullopt;
                bytes += (slots - 1) * length;
            }
        }
        // inheritFilterFields copies envelope defaults only into groups without an override.
        for (auto key : FilterFieldNames) {
            if (!group.contains(key)) {
                if (auto value = envelope.find(key); value != envelope.end()) {
                    auto const length = value->dump().size();
                    if (length > MaxBytes - bytes)
                        return std::nullopt;
                    bytes += length;
                }
            }
        }
    }
    return std::max(partitions, (bytes + BytesPerCredit - 1) / BytesPerCredit);
}

InteractiveWindowBudget::InteractiveWindowBudget(size_t limit, size_t smallReserve)
    : limit_(limit), smallReserve_(std::min(smallReserve, limit))
{
}

InteractiveWindowBudget::Account::Account(std::shared_ptr<InteractiveWindowBudget> budget)
    : budget_(std::move(budget))
{
}

size_t InteractiveWindowBudget::Account::charge(size_t largest, size_t sum)
{
    return std::max(ReplacementOverlap * largest, sum);
}

InteractiveWindowBudget::LeasePtr InteractiveWindowBudget::Account::tryAcquire(size_t credits)
{
    if (credits == 0 || credits > MaxWindowCredits)
        throw std::invalid_argument("Expected the cost of one nonempty interactive window");

    std::lock_guard lock(budget_->mutex_);
    auto const nextSum = sum_ + credits;
    auto const largest = weights_.empty() ? credits : std::max(credits, *weights_.rbegin());
    auto const nextCharge = charge(largest, nextSum);
    auto const limit = largest <= SmallWindow && nextSum <= ReplacementOverlap * SmallWindow ?
        budget_->limit_ :
        budget_->limit_ - budget_->smallReserve_;
    size_t const growth = nextCharge - charged_;
    // Replacing a window within its prepaid overlap is always possible, even at capacity.
    // A rapid pan retaining many older partial backend requests must pay for those as well.
    if (nextSum > MaxAccountCredits ||
        (growth && growth > limit - std::min(limit, budget_->reserved_))) {
        ++budget_->busy_;
        return {};
    }
    auto lease = LeasePtr(new Lease(shared_from_this()));
    weights_.insert(credits);
    budget_->reserved_ += growth;
    budget_->peak_ = std::max(budget_->peak_, budget_->reserved_);
    charged_ = nextCharge;
    sum_ = nextSum;
    lease->credits_ = credits;
    return lease;
}

void InteractiveWindowBudget::Account::release(size_t credits)
{
    if (!credits)
        return;
    std::lock_guard lock(budget_->mutex_);
    weights_.erase(weights_.find(credits));
    sum_ -= credits;
    auto const remaining = charge(weights_.empty() ? 0 : *weights_.rbegin(), sum_);
    budget_->reserved_ -= charged_ - remaining;
    charged_ = remaining;
}

InteractiveWindowBudget::Lease::Lease(std::shared_ptr<Account> account)
    : account_(std::move(account))
{
}
InteractiveWindowBudget::Lease::~Lease()
{
    account_->release(credits_);
}

nlohmann::json InteractiveWindowBudget::statistics() const
{
    std::lock_guard lock(mutex_);
    return {
        {"limit-credits", limit_},
        {"small-reserve-credits", smallReserve_},
        {"reserved-credits", reserved_},
        {"peak-reserved-credits", peak_},
        {"busy-rejections", busy_}};
}

}  // namespace mapget::detail
