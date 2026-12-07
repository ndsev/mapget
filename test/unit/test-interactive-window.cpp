// Copyright (c) Navigation Data Standard e.V. - See "LICENSE" file.

#include "../../libs/http-service/src/interactive-window.h"

#include <catch2/catch_test_macros.hpp>
#include <vector>

using mapget::detail::InteractiveWindowBudget;
using mapget::detail::InteractiveWindowSize;
using nlohmann::json;

TEST_CASE(
    "Interactive admission counts logical demand before normalization",
    "[interactive-window]")
{
    json first = {{"requests", {{{"partitions", std::vector<int>(127, 5)}}}}};
    json next = {{"requests", {{{"tileIds", {5}}}}}};
    InteractiveWindowSize size;
    REQUIRE(size.include(first, first.dump().size(), nullptr));
    REQUIRE(size.include(next, next.dump().size(), &first));
    CHECK(size.partitions == size.MaxPartitions);
    // Duplicate IDs still cost a slot on ingress. Chunk boundaries do not reset capacity.
    CHECK_FALSE(size.include(next, next.dump().size(), &first));

    json emptyGroups = {
        {"requests", std::vector<json>(size.MaxPartitions, {{"tileIds", json::array()}})}};
    size = {};
    REQUIRE(size.include(emptyGroups, emptyGroups.dump().size(), nullptr));
    CHECK(size.partitions == size.MaxPartitions);
    CHECK_FALSE(size.include(next, next.dump().size(), nullptr));
}

TEST_CASE(
    "Interactive admission bounds metadata even for few or duplicate output keys",
    "[interactive-window]")
{
    json one = {{"requests", {{{"tileIds", {1}}}}}};
    InteractiveWindowSize size;
    REQUIRE(size.include(one, size.MaxBytes, nullptr));
    CHECK_FALSE(size.include(one, 1, &one));

    // The logical metadata budget also covers materialized key names and inherited
    // filter fields. Neither a second group nor a second legacy chunk evades it.
    json names = {
        {"requests", {{{"mapId", std::string(9000, 'm')}, {"tileIds", std::vector<int>(128, 1)}}}}};
    size = {};
    CHECK_FALSE(size.include(names, names.dump().size(), nullptr));

    json defaults = {
        {"channels", json::array({std::string(12000, 'v')})},
        {"requests", json::array()}};
    json groups = {{"requests", std::vector<json>(100, {{"tileIds", {1}}})}};
    size = {};
    REQUIRE(size.include(defaults, defaults.dump().size(), nullptr));
    CHECK_FALSE(size.include(groups, groups.dump().size(), &defaults));
    groups["channels"] = json::array({"override"});
    size = {};
    REQUIRE(size.include(groups, groups.dump().size(), &defaults));
}

TEST_CASE(
    "Window admission reserves replacement capacity and isolates small viewers",
    "[interactive-window]")
{
    auto budget = std::make_shared<InteractiveWindowBudget>(120, 24);
    auto slow = std::make_shared<InteractiveWindowBudget::Account>(budget);
    auto other = std::make_shared<InteractiveWindowBudget::Account>(budget);
    auto smallAccount = std::make_shared<InteractiveWindowBudget::Account>(budget);
    InteractiveWindowBudget::LeasePtr active, running, mailbox, extra, otherWindow, smallWindow;
    auto reserved = [&]
    {
        return budget->statistics().at("reserved-credits").get<size_t>();
    };
    REQUIRE(slow->tryCharge(active, 16));
    REQUIRE(other->tryCharge(otherWindow, 16));
    CHECK(reserved() == 96);
    REQUIRE(slow->tryCharge(running, 16));
    REQUIRE(slow->tryCharge(mailbox, 16));
    CHECK(reserved() == 96);
    REQUIRE_FALSE(slow->tryCharge(extra, 16));  // no server waiting list
    CHECK_FALSE(extra);
    REQUIRE_FALSE(
        other->tryCharge(otherWindow, 17));  // rejected growth leaves the old lease intact
    REQUIRE(smallAccount->tryCharge(smallWindow, 8));
    CHECK(reserved() == 120);

    // Stage -> mailbox -> backend references are ownership transfers, not three
    // charges. A retained in-flight consumer still owns its share after disconnect.
    auto backend = active;
    active.reset();
    running.reset();
    mailbox.reset();
    slow.reset();
    CHECK(reserved() == 120);
    backend.reset();
    CHECK(reserved() == 72);
    REQUIRE(other->tryCharge(otherWindow, 17));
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
        InteractiveWindowBudget::LeasePtr window;
        REQUIRE(viewer->tryCharge(window, 256));
        retained.push_back(std::move(window));
    }
    InteractiveWindowBudget::LeasePtr next;
    CHECK_FALSE(viewer->tryCharge(next, 1));
    CHECK(budget->statistics().at("reserved-credits") == 8 * 256);
    retained.pop_back();
    REQUIRE(viewer->tryCharge(next, 256));
    retained.clear();
    next.reset();
    CHECK(budget->statistics().at("reserved-credits") == 0);
}
