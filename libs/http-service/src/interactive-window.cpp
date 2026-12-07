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
constexpr size_t MaxAccountCredits = 8 *
    (InteractiveWindowSize::MaxBytes / InteractiveWindowSize::BytesPerCredit);
}  // namespace

bool InteractiveWindowSize::include(
    nlohmann::json const& envelope,
    size_t wireBytes,
    nlohmann::json const* firstChunk)
{
    auto const requests = envelope.find("requests");
    if (requests == envelope.end() || !requests->is_array())
        throw std::invalid_argument("Missing or invalid 'requests' array");

    if (wireBytes > MaxBytes - bytes || requests->size() > MaxPartitions - partitions)
        return false;
    bytes += wireBytes;

    for (auto const& group : *requests) {
        auto const ids = group.find(group.contains("partitions") ? "partitions" : "tileIds");
        size_t const slots = ids != group.end() && ids->is_array() ?
            std::max<size_t>(1, ids->size()) :
            1;
        if (slots > MaxPartitions - partitions)
            return false;
        partitions += slots;

        // A group-level name becomes part of each output key. A short wire request with
        // repeated long identities must not expand beyond the same metadata budget.
        auto const effectiveField = [&](std::string_view key) -> nlohmann::json const*
        {
            for (auto const* object : {&group, &envelope, firstChunk}) {
                if (object) {
                    if (auto i = object->find(key); i != object->end())
                        return &*i;
                }
            }
            return nullptr;
        };
        for (auto name : {"mapId", "layerId", "filterId"}) {
            auto const* value = effectiveField(name);
            if (value && value->is_string()) {
                auto const length = value->get_ref<std::string const&>().size();
                if (length && slots - 1 > (MaxBytes - bytes) / length)
                    return false;
                bytes += (slots - 1) * length;
            }
        }
        // Account for copies made by inheritFilterFields, including defaults retained
        // from the first legacy chunk. Ordinary erdblick groups carry their own fields.
        for (auto key : FilterFieldNames) {
            if (!group.contains(key)) {
                if (auto const* value = effectiveField(key)) {
                    auto const length = value->dump().size();
                    if (length > MaxBytes - bytes)
                        return false;
                    bytes += length;
                }
            }
        }
    }
    return true;
}

size_t InteractiveWindowSize::credits() const
{
    return std::max<size_t>({1, partitions, (bytes + BytesPerCredit - 1) / BytesPerCredit});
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

bool InteractiveWindowBudget::Account::tryCharge(LeasePtr& lease, size_t credits)
{
    if (lease && lease->account_.get() != this)
        throw std::logic_error("Interactive window belongs to a different connection");

    std::lock_guard lock(budget_->mutex_);
    auto const previous = lease ? lease->credits_ : 0;
    if (credits <= previous)
        return true;
    auto const nextSum = sum_ + (credits - previous);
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
        return false;
    }
    if (!lease)
        lease.reset(new Lease(shared_from_this()));
    weights_.insert(credits);
    if (previous)
        weights_.erase(weights_.find(previous));
    budget_->reserved_ += growth;
    budget_->peak_ = std::max(budget_->peak_, budget_->reserved_);
    charged_ = nextCharge;
    sum_ = nextSum;
    lease->credits_ = credits;
    return true;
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
