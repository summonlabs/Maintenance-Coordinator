// Maintenance Coordinator - DCCP Physical Fleet Lifecycle
// Preconditions: what is evaluated, what it concerns, and that an explanation says
// what the commands do.

#include <algorithm>
#include <limits>

#include "contract/world.hpp"

using namespace mc;            // NOLINT(google-build-using-namespace)
using namespace mc::contract;  // NOLINT(google-build-using-namespace)

namespace {

IncidentRecord incident(const char* id, std::vector<TargetRef> targets, bool hard) {
    IncidentRecord record;
    record.id = IncidentId::parse(id).value();
    record.targets = std::move(targets);
    record.severity = Severity::High;
    record.active = true;
    record.hard_block = hard;
    record.summary = "cooling degradation";
    return record;
}

PlanPhase phase_after_evaluation(Window& window) {
    auto evaluated = window.evaluate();
    MC_REQUIRE_OK(evaluated);
    return evaluated.value().plan.phase;
}

FacilitySnapshot finalized(FacilitySnapshot facility) {
    facility.finalize();
    return facility;
}

}  // namespace

MC_TEST(a_rack_repair_passes_every_gate) {
    Harness harness("gates-plain", make_facility());
    Window window(harness, "w", rack_scope());
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Evaluating);
    MC_CHECK(window.explain().can_approve);
    MC_REQUIRE_OK(window.approve());
}

MC_TEST(two_capacity_pools_of_one_site_can_be_evaluated) {
    FacilitySnapshot facility = make_facility();
    CapacityPool second = facility.capacity_pools.front();
    second.id = CapacityPoolId::parse("pool-b").value();
    facility.capacity_pools.push_back(second);
    Harness harness("gates-pools", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Evaluating);
}

MC_TEST(two_incidents_with_one_summary_can_be_evaluated) {
    FacilitySnapshot facility = make_facility();
    facility.incidents = {incident("i1", {target(TargetKind::Rack, "rack-01")}, false),
                          incident("i2", {target(TargetKind::Rack, "rack-01")}, false)};
    Harness harness("gates-incidents", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
    MC_CHECK_EQ(window.record().evaluation->blocking().size(), static_cast<std::size_t>(2));
}

MC_TEST(a_facility_that_lists_only_assets_can_be_evaluated) {
    FacilitySnapshot facility = make_facility();
    facility.redundancy_groups.clear();
    facility.capacity_pools.clear();
    facility.power_domains.clear();
    facility.cooling_zones.clear();
    facility.fabric_segments.clear();
    Harness harness("gates-assets", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Evaluating);
}

MC_TEST(what_happens_to_a_site_concerns_its_plant) {
    FacilitySnapshot facility = make_facility();
    facility.incidents = {incident("i1", {target(TargetKind::Site, "site-a")}, true)};
    for (const auto& [kind, name] : {std::pair{TargetKind::PowerDomain, "pd-a"},
                                     std::pair{TargetKind::CoolingZone, "cz-a"},
                                     std::pair{TargetKind::FabricSegment, "fs-a"}}) {
        Harness harness(std::string("gates-plant-") + name, finalized(facility));
        Window window(harness, "w", scope_of(kind, name), MaintenanceActivity::Inspection);
        MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
        MC_CHECK_CODE(window.approve(), ErrorCode::ActiveIncident);
    }
}

MC_TEST(a_site_and_its_power_domain_are_not_worked_on_at_once) {
    Harness harness("gates-site-domain", make_facility());
    Window domain(harness, "domain", scope_of(TargetKind::PowerDomain, "pd-a"), MaintenanceActivity::PowerWork);
    domain.start();
    Window site(harness, "site", scope_of(TargetKind::Site, "site-a"), MaintenanceActivity::Inspection);
    auto evaluated = site.evaluate();
    MC_REQUIRE_OK(evaluated);
    const std::vector<ConditionResult> blocking = evaluated.value().evaluation->blocking();
    MC_CHECK(std::any_of(blocking.begin(), blocking.end(), [](const ConditionResult& condition) {
        return condition.condition == ErrorCode::ConcurrentMaintenanceConflict;
    }));
}

MC_TEST(an_exception_covers_the_part_of_an_incident_in_scope) {
    FacilitySnapshot facility = make_facility();
    facility.incidents = {
        incident("i1", {target(TargetKind::Rack, "rack-01"), target(TargetKind::Rack, "rack-02")}, false)};
    Harness harness("gates-incident-part", finalized(facility));
    Window window(harness, "w", rack_scope("rack-02"));
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
    MC_REQUIRE_OK(window.waive(ErrorCode::ActiveIncident, target(TargetKind::Rack, "rack-02")));
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Evaluating);
}

MC_TEST(a_soft_facility_wide_window_can_be_waived) {
    FacilitySnapshot facility = make_facility();
    BlackoutPeriod freeze;
    freeze.id = BlackoutId::parse("b1").value();
    freeze.start = kWindowStart;
    freeze.end = kWindowEnd;
    freeze.hard = false;
    freeze.reason = "change freeze";
    facility.blackouts = {freeze};
    Harness harness("gates-freeze", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
    MC_REQUIRE_OK(window.waive(ErrorCode::ProtectedWindowActive, target(TargetKind::Rack, "rack-01")));
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Evaluating);
}

MC_TEST(a_shortfall_of_the_serving_plant_can_be_waived) {
    FacilitySnapshot facility = make_facility();
    facility.power_domains.front().headroom.measured = false;
    facility.cooling_zones.front().headroom.measured = false;
    Harness harness("gates-plant-waiver", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
    MC_REQUIRE_OK(window.waive(ErrorCode::PowerHeadroomInsufficient, target(TargetKind::PowerDomain, "pd-a")));
    MC_REQUIRE_OK(window.waive(ErrorCode::CoolingHeadroomInsufficient, target(TargetKind::CoolingZone, "cz-a")));
    MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Evaluating);
    MC_CHECK_CODE(window.waive(ErrorCode::ActiveIncident, target(TargetKind::Rack, "rack-02")),
                  ErrorCode::ScopeViolation);
}

MC_TEST(large_unit_counts_do_not_wrap_into_safety) {
    {
        FacilitySnapshot facility = make_facility();
        facility.redundancy_groups.front().required_units = (std::numeric_limits<std::uint32_t>::max)();
        facility.policy.min_redundancy_margin_units = 1;
        Harness harness("gates-wrap-floor", finalized(facility));
        Window window(harness, "w", rack_scope());
        MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
    }
    {
        FacilitySnapshot facility = make_facility();
        for (auto& asset : facility.assets) {
            asset.capacity_units = 0x80000000U;
        }
        Harness harness("gates-wrap-sum", finalized(facility));
        Window window(harness, "w", rack_scope());
        MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
    }
    {
        FacilitySnapshot facility = make_facility();
        facility.power_domains.front().headroom.available_units = (std::numeric_limits<std::int64_t>::min)();
        Harness harness("gates-wrap-headroom", finalized(facility));
        Window window(harness, "w", rack_scope());
        MC_CHECK_EQ(phase_after_evaluation(window), PlanPhase::Blocked);
    }
}

MC_TEST(the_window_limit_of_a_rack_is_enforced) {
    for (const std::uint32_t allowed : {1U, 2U}) {
        FacilitySnapshot facility = make_facility();
        facility.policy.max_concurrent_windows_per_rack = allowed;
        Harness harness("gates-rack-limit-" + std::to_string(allowed), finalized(facility));
        Window first(harness, "first", scope_of(TargetKind::Asset, "asset-01"));
        first.start();
        Window second(harness, "second", scope_of(TargetKind::Asset, "asset-02"));
        MC_CHECK_EQ(phase_after_evaluation(second),
                    allowed == 1U ? PlanPhase::Blocked : PlanPhase::Evaluating);
        Window elsewhere(harness, "elsewhere", scope_of(TargetKind::Asset, "asset-03"));
        MC_CHECK_EQ(phase_after_evaluation(elsewhere), PlanPhase::Evaluating);
    }
}

MC_TEST(an_instant_that_does_not_fit_is_refused) {
    Timestamp value = 7;
    for (const char* text : {"2263-01-01T00:00:00Z", "9999-12-31T23:59:59Z", "1600-01-01T00:00:00Z",
                             "0001-01-01T00:00:00Z"}) {
        MC_CHECK_MSG(!parse_timestamp(text, value), text);
    }
    MC_CHECK_EQ(value, Timestamp{7});
    MC_CHECK(parse_timestamp("2262-04-01T00:00:00Z", value));
    MC_CHECK_EQ(format_timestamp(value), std::string("2262-04-01T00:00:00Z"));
}

MC_TEST(an_explanation_says_what_the_commands_do) {
    // Approval: the facility moved on after the evaluation.
    {
        Harness harness("gates-explain-approve", make_facility());
        Window window(harness, "w", rack_scope());
        MC_REQUIRE_OK(window.evaluate());
        MC_CHECK(window.explain().can_approve);
        InstallFacilityRequest install;
        install.facility = make_facility(2U);
        MC_REQUIRE_OK(harness.install(install, "install-2"));
        MC_CHECK(!window.explain().can_approve);
        MC_CHECK_CODE(window.approve(), ErrorCode::StaleFacilityEpoch);
    }
    // Beginning: another window took the scope, and later the approval ran out.
    {
        FacilitySnapshot facility = make_facility();
        facility.policy.approval_validity_nanos = 2LL * kNanosPerHour;
        Harness harness("gates-explain-begin", finalized(facility));
        Window first(harness, "first", rack_scope());
        Window second(harness, "second", rack_scope());
        for (Window* window : {&first, &second}) {
            MC_REQUIRE_OK(window->evaluate());
            MC_REQUIRE_OK(window->approve());
            MC_REQUIRE_OK(window->derive());
        }
        for (Window* window : {&first, &second}) {
            MC_REQUIRE_OK(window->observe_stage(ObligationStage::PreDrain));
            MC_REQUIRE_OK(window->observe_stage(ObligationStage::Isolation));
        }
        MC_CHECK(!second.explain().can_begin);
        MC_CHECK_CODE(second.begin(), ErrorCode::ConcurrentMaintenanceConflict);
        MC_REQUIRE_OK(first.cancel());
        MC_CHECK(second.explain().can_begin);
        harness.clock().advance(3LL * kNanosPerHour);
        MC_CHECK(!second.explain().can_begin);
        MC_CHECK_CODE(second.begin(), ErrorCode::StaleApproval);
    }
}
MC_TEST_MAIN()
