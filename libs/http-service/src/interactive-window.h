// Copyright (c) Navigation Data Standard e.V. - See "LICENSE" file.

#pragma once

#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

#include <nlohmann/json.hpp>

namespace mapget::detail
{

/**
 * Reserve process-wide credits for interactive request bookkeeping.
 * Each socket owns an Account. Copies of the same Lease share one charge as the window
 * moves from ingress to the mailbox, reconciliation, and its backend consumers.
 */
class InteractiveWindowBudget
{
public:
    static constexpr size_t MaxPartitions = 128;
    static constexpr size_t MaxBytes = 1024 * 1024;

    /** Measure one complete replacement before expanding output keys. An empty withdrawal
     * costs zero; nullopt means it exceeds the window. A missing or non-array requests field
     * throws. */
    [[nodiscard]] static std::optional<size_t>
    requiredCredits(nlohmann::json const& envelope, size_t wireBytes);

    class Account;
    class Lease;
    using LeasePtr = std::shared_ptr<Lease>;

    /** A reserve accessible only to small accounts keeps bulk viewports from taking every credit.
     */
    explicit InteractiveWindowBudget(size_t limit = 24576, size_t smallReserve = 384);

    /** Inspect admitted work without traversing any session, result buffer, or tile cache. */
    [[nodiscard]] nlohmann::json statistics() const;

    class Account : public std::enable_shared_from_this<Account>
    {
    public:
        /** The budget and account outlive disconnected sockets with a retiring backend callback. */
        explicit Account(std::shared_ptr<InteractiveWindowBudget> budget);

        /** Reserve a nonempty window's full cost once. Null means busy, not queued. */
        [[nodiscard]] LeasePtr tryAcquire(size_t credits);

    private:
        friend class Lease;
        /** Return the window's credits when its last lease owner releases it. */
        void release(size_t credits);

        /** Prepay the common active/running/mailbox overlap; count all older retained owners too.
         */
        static size_t charge(size_t largest, size_t sum);

        std::shared_ptr<InteractiveWindowBudget> budget_;
        std::multiset<size_t> weights_;
        size_t sum_ = 0;
        size_t charged_ = 0;
    };

    class Lease
    {
    public:
        Lease(Lease const&) = delete;
        Lease& operator=(Lease const&) = delete;
        ~Lease();

    private:
        friend class Account;
        explicit Lease(std::shared_ptr<Account> account);
        std::shared_ptr<Account> account_;
        size_t credits_ = 0;
    };

private:
    size_t const limit_;
    size_t const smallReserve_;
    mutable std::mutex mutex_;
    size_t reserved_ = 0;
    size_t peak_ = 0;
    size_t busy_ = 0;
};

}  // namespace mapget::detail
