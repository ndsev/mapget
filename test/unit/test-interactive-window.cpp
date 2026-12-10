// Copyright (c) Navigation Data Standard e.V. - See "LICENSE" file.

#include "../../libs/http-service/src/interactive-window.h"

#include <catch2/catch_test_macros.hpp>
#include <stdexcept>
#include <vector>

using mapget::detail::InteractiveWindowBudget;
using nlohmann::json;

TEST_CASE(
    "Interactive admission counts logical demand before normalization",
    "[interactive-window]")
{
    json groups = {{"requests", {{{"partitions", std::vector<int>(127, 5)}}, {{"tileIds", {5}}}}}};
    auto const cost = [&]
    {
        return InteractiveWindowBudget::requiredCredits(groups, groups.dump().size());
    };
    // Two groups in one message share a limit; duplicate IDs are not free.
    CHECK(cost() == InteractiveWindowBudget::MaxPartitions);
    groups["requests"][1]["tileIds"].push_back(5);
    CHECK_FALSE(cost().has_value());

    groups["requests"] =
        std::vector<json>(InteractiveWindowBudget::MaxPartitions, {{"tileIds", json::array()}});
    CHECK(cost() == InteractiveWindowBudget::MaxPartitions);
    groups["requests"].push_back({{"tileIds", json::array()}});
    CHECK_FALSE(cost().has_value());
}

TEST_CASE(
    "Interactive admission bounds metadata even for few or duplicate output keys",
    "[interactive-window]")
{
    using Budget = InteractiveWindowBudget;
    json one = {{"requests", {{{"tileIds", {1}}}}}};
    CHECK(Budget::requiredCredits(one, 4097) == 2);
    CHECK(Budget::requiredCredits(one, Budget::MaxBytes) == 256);
    CHECK_FALSE(Budget::requiredCredits(one, Budget::MaxBytes + 1).has_value());
    CHECK_THROWS_AS(Budget::requiredCredits({{"requests", nullptr}}, 10), std::invalid_argument);
    CHECK(Budget::requiredCredits({{"requests", json::array()}}, Budget::MaxBytes + 1) == 0);

    // Names are copied into every output key. Envelope defaults are copied only
    // into groups that do not override the field.
    json names = {
        {"requests", {{{"mapId", std::string(9000, 'm')}, {"tileIds", std::vector<int>(128, 1)}}}}};
    CHECK_FALSE(Budget::requiredCredits(names, names.dump().size()).has_value());

    json groups = {
        {"channels", json::array({std::string(12000, 'v')})},
        {"requests", std::vector<json>(100, {{"tileIds", {1}}})}};
    CHECK_FALSE(Budget::requiredCredits(groups, groups.dump().size()).has_value());
    for (auto& group : groups["requests"])
        group["channels"] = json::array({"override"});
    CHECK(Budget::requiredCredits(groups, groups.dump().size()) == 100);
}

TEST_CASE(
    "Window admission reserves replacement capacity and isolates small viewers",
    "[interactive-window]")
{
    auto budget = std::make_shared<InteractiveWindowBudget>(120, 24);
    auto slow = std::make_shared<InteractiveWindowBudget::Account>(budget);
    auto other = std::make_shared<InteractiveWindowBudget::Account>(budget);
    auto smallAccount = std::make_shared<InteractiveWindowBudget::Account>(budget);
    auto reserved = [&]
    {
        return budget->statistics().at("reserved-credits").get<size_t>();
    };
    auto active = slow->tryAcquire(16);
    auto otherWindow = other->tryAcquire(16);
    REQUIRE(active);
    REQUIRE(otherWindow);
    CHECK(reserved() == 96);
    auto running = slow->tryAcquire(16);
    auto mailbox = slow->tryAcquire(16);
    REQUIRE(running);
    REQUIRE(mailbox);
    CHECK(reserved() == 96);
    REQUIRE_FALSE(slow->tryAcquire(16));   // no server waiting list
    REQUIRE_FALSE(other->tryAcquire(17));  // refusal does not revoke the existing window
    auto smallWindow = smallAccount->tryAcquire(8);
    REQUIRE(smallWindow);
    CHECK(reserved() == 120);

    // The mailbox and backend can share a lease. A retiring backend consumer
    // still owns its share after the socket goes away.
    auto backend = active;
    active.reset();
    running.reset();
    mailbox.reset();
    slow.reset();
    CHECK(reserved() == 120);
    backend.reset();
    CHECK(reserved() == 72);
    auto replacement = other->tryAcquire(17);
    REQUIRE(replacement);
    replacement.reset();
    smallWindow.reset();
    otherWindow.reset();
    CHECK(reserved() == 0);
    CHECK(budget->statistics().at("busy-rejections") == 2);
}

TEST_CASE(
    "Retaining one output across many pans cannot bank unlimited old window owners",
    "[interactive-window]")
{
    auto budget = std::make_shared<InteractiveWindowBudget>();
    auto viewer = std::make_shared<InteractiveWindowBudget::Account>(budget);
    std::vector<InteractiveWindowBudget::LeasePtr> retained;
    for (size_t i = 0; i != 8; ++i) {
        auto window = viewer->tryAcquire(256);
        REQUIRE(window);
        retained.push_back(std::move(window));
    }
    CHECK_FALSE(viewer->tryAcquire(1));
    CHECK(budget->statistics().at("reserved-credits") == 8 * 256);
    retained.pop_back();
    auto next = viewer->tryAcquire(256);
    REQUIRE(next);
    retained.clear();
    next.reset();
    CHECK(budget->statistics().at("reserved-credits") == 0);
}
