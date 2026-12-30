// Maintenance Coordinator - DCCP Physical Fleet Lifecycle
// The life of a plan: what moves it, and what evidence it needs.

#include "contract/world.hpp"

using namespace mc;            // NOLINT(google-build-using-namespace)
using namespace mc::contract;  // NOLINT(google-build-using-namespace)

namespace {

FacilitySnapshot finalized(FacilitySnapshot facility) {
    facility.finalize();
    return facility;
}

void install(Harness& harness, FacilitySnapshot facility, const char* attempt) {
    InstallFacilityRequest request;
    request.facility = std::move(facility);
    MC_REQUIRE_OK(harness.install(request, attempt));
}

FacilitySnapshot without_presence() {
    FacilitySnapshot facility = make_facility();
    facility.policy.require_personnel_evidence = false;
    return finalized(facility);
}

}  // namespace

MC_TEST(an_ordinary_window_completes) {
    Harness harness("life-plain", make_facility());
    Window window(harness, "w", rack_scope());
    window.start();
    MC_REQUIRE_OK(window.progress(ProgressKind::WorkCompleted));
    MC_REQUIRE_OK(window.observe_stage(ObligationStage::Completion));
    MC_REQUIRE_OK(window.verify());
    MC_CHECK(window.explain().can_complete);
    MC_REQUIRE_OK(window.complete());
    MC_CHECK_EQ(window.record().phase, PlanPhase::Complete);
}

MC_TEST(a_blocked_plan_can_go_on_when_the_facility_changed) {
    FacilitySnapshot blocked = make_facility();
    IncidentRecord incident;
    incident.id = IncidentId::parse("i1").value();
    incident.targets = {target(TargetKind::Rack, "rack-01")};
    incident.active = true;
    incident.hard_block = true;
    incident.summary = "water";
    blocked.incidents = {incident};
    Harness harness("life-changed", finalized(blocked));
    Window window(harness, "w", rack_scope());
    auto first = window.evaluate();
    MC_REQUIRE_OK(first);
    MC_CHECK_EQ(first.value().plan.phase, PlanPhase::Blocked);
    MC_CHECK_EQ(window.revision.value(), 1ULL);

    install(harness, make_facility(2U, 2U), "install-2");
    auto second = window.evaluate();
    MC_REQUIRE_OK(second);
    MC_CHECK_EQ(second.value().plan.phase, PlanPhase::Evaluating);
    // Another view is another revision, and the first one is kept.
    MC_CHECK_EQ(window.revision.value(), 2ULL);
    MC_REQUIRE(second.value().plan.history.size() == 1U);
    MC_CHECK_EQ(second.value().plan.history.front().revision.value(), 1ULL);
    MC_REQUIRE_OK(window.approve());
    MC_REQUIRE_OK(window.derive());

    // An evaluation against the same view stays the same revision.
    Window plain(harness, "plain", rack_scope("rack-02"));
    MC_REQUIRE_OK(plain.evaluate());
    MC_REQUIRE_OK(plain.evaluate());
    MC_CHECK_EQ(plain.revision.value(), 1ULL);
}

MC_TEST(a_plan_whose_target_is_gone_is_not_evaluated) {
    Harness harness("life-gone", make_facility());
    Window window(harness, "w", rack_scope("rack-02"));
    FacilitySnapshot smaller = make_facility(2U);
    smaller.assets.resize(2);
    smaller.redundancy_groups.front().members.resize(2);
    install(harness, finalized(smaller), "install-2");
    MC_CHECK_CODE(window.evaluate(), ErrorCode::UnknownTarget);
}

MC_TEST(an_expired_exception_does_not_carry_an_approval) {
    FacilitySnapshot facility = make_facility();
    facility.power_domains.front().headroom.measured = false;
    Harness harness("life-expired", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_REQUIRE_OK(
        window.waive(ErrorCode::PowerHeadroomInsufficient, target(TargetKind::PowerDomain, "pd-a"), kNanosPerHour));
    auto evaluated = window.evaluate();
    MC_REQUIRE_OK(evaluated);
    MC_CHECK_EQ(evaluated.value().plan.phase, PlanPhase::Evaluating);
    harness.clock().advance(2LL * kNanosPerHour);
    MC_CHECK(!window.explain().can_approve);
    MC_CHECK_CODE(window.approve(), ErrorCode::ExceptionExpired);
}

MC_TEST(a_waived_redundancy_is_whole_again_after_the_work) {
    FacilitySnapshot facility = make_facility();
    facility.redundancy_groups.front().required_units = 3;
    Harness harness("life-waived", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_REQUIRE_OK(window.waive(ErrorCode::RedundancyInsufficient, target(TargetKind::Site, "site-a")));
    window.start();
    MC_REQUIRE_OK(window.progress(ProgressKind::WorkCompleted));
    MC_REQUIRE_OK(window.observe_stage(ObligationStage::Completion));
    MC_REQUIRE_OK(window.verify());
    MC_REQUIRE_OK(window.complete());
}

MC_TEST(a_stopped_window_ends_only_with_its_redundancy) {
    // The group is short of units whether or not the rack is in service.
    FacilitySnapshot facility = make_facility();
    facility.redundancy_groups.front().observed_available_units = 1;
    Harness harness("life-stopped", finalized(facility));
    Window window(harness, "w", rack_scope());
    MC_REQUIRE_OK(window.waive(ErrorCode::RedundancyInsufficient, target(TargetKind::Site, "site-a")));
    window.start();
    MC_REQUIRE_OK(window.progress(ProgressKind::WorkStopped));
    MC_REQUIRE_OK(window.observe_stage(ObligationStage::Completion));
    MC_CHECK(!window.explain().can_complete);
    MC_CHECK(!window.explain().can_cancel);
    MC_CHECK_CODE(window.complete(), ErrorCode::RedundancyInsufficient);
    MC_CHECK_CODE(window.cancel(), ErrorCode::RedundancyInsufficient);
}

MC_TEST(completion_is_not_proven_before_the_work_begins) {
    Harness harness("life-early", make_facility());
    Window window(harness, "w", rack_scope());
    MC_REQUIRE_OK(window.evaluate());
    MC_REQUIRE_OK(window.approve());
    MC_REQUIRE_OK(window.derive());
    MC_CHECK_CODE(window.observe(ObligationKind::MaintenanceVerified), ErrorCode::IllegalPhase);
    MC_REQUIRE_OK(window.observe_stage(ObligationStage::PreDrain));
    MC_REQUIRE_OK(window.observe_stage(ObligationStage::Isolation));
    MC_CHECK_CODE(window.observe(ObligationKind::DrainRelease), ErrorCode::IllegalPhase);
    MC_REQUIRE_OK(window.begin());
    MC_REQUIRE_OK(window.observe(ObligationKind::WorkStopConfirmed));
}

MC_TEST(work_that_needs_no_drain_is_ready_at_once) {
    Harness harness("life-inspection", without_presence());
    Window window(harness, "w", rack_scope(), MaintenanceActivity::Inspection);
    MC_REQUIRE_OK(window.evaluate());
    MC_REQUIRE_OK(window.approve());
    auto derived = window.derive();
    MC_REQUIRE_OK(derived);
    MC_CHECK_EQ(derived.value().plan.phase, PlanPhase::Ready);
    MC_REQUIRE_OK(window.begin());
}

MC_TEST(an_interrupted_inspection_can_be_recovered) {
    Harness harness("life-inspection-recovery", without_presence());
    Window window(harness, "w", rack_scope(), MaintenanceActivity::Inspection);
    // Presence evidence only makes the plan ready on a release that waits for some.
    MC_REQUIRE_OK(window.evaluate());
    MC_REQUIRE_OK(window.approve());
    MC_REQUIRE_OK(window.derive());
    MC_REQUIRE_OK(window.begin());
    auto recovered = window.recover();
    MC_REQUIRE_OK(recovered);
    MC_CHECK_EQ(recovered.value().plan.phase, PlanPhase::Restore);
    MC_CHECK_CODE(window.complete(), ErrorCode::RecoveryRequired);
    // This work owes no confirmed stop, so its verification is what clears it.
    MC_REQUIRE_OK(window.observe(ObligationKind::MaintenanceVerified));
    MC_CHECK(!window.record().recovery_required);
    MC_REQUIRE_OK(window.complete());
}

MC_TEST(an_interrupted_window_moves_only_on_fresh_evidence) {
    Harness harness("life-interrupted", make_facility());
    Window verifying(harness, "one", rack_scope());
    verifying.start();
    MC_REQUIRE_OK(verifying.progress(ProgressKind::WorkCompleted));
    MC_REQUIRE_OK(verifying.observe_stage(ObligationStage::Completion));
    MC_REQUIRE_OK(verifying.recover());
    MC_CHECK_CODE(verifying.verify(), ErrorCode::RecoveryRequired);

    Harness other("life-interrupted-cancel", make_facility());
    Window stopped(other, "two", rack_scope());
    stopped.start();
    MC_REQUIRE_OK(stopped.progress(ProgressKind::WorkStopped));
    MC_REQUIRE_OK(stopped.observe_stage(ObligationStage::Completion));
    MC_REQUIRE_OK(stopped.recover());
    MC_CHECK(!stopped.explain().can_cancel);
    MC_CHECK_CODE(stopped.cancel(), ErrorCode::RecoveryRequired);
    MC_REQUIRE_OK(stopped.observe(ObligationKind::WorkStopConfirmed));
    MC_CHECK(stopped.explain().can_cancel);
    MC_REQUIRE_OK(stopped.cancel());
}

MC_TEST(every_window_in_flight_is_recovered) {
    FacilitySnapshot facility = make_facility();
    facility.redundancy_groups.clear();
    Harness harness("life-recover-all", finalized(facility));
    Window first(harness, "first", rack_scope("rack-01"));
    Window second(harness, "second", rack_scope("rack-02"));
    first.start();
    second.start();
    RecoverRequest request;
    MC_REQUIRE_OK(harness.coordinator().recover(harness.with_attempt(request, "recover-1")));
    MC_CHECK(first.record().recovery_required);
    MC_CHECK(second.record().recovery_required);
    // Asked again, nothing is left to recover and no evidence is outdated.
    const CommitSequence before = harness.store().snapshot().value().sequence;
    MC_REQUIRE_OK(harness.coordinator().recover(harness.with_attempt(request, "recover-2")));
    MC_REQUIRE_OK(first.recover());
    MC_CHECK(harness.store().snapshot().value().sequence == before);
}

MC_TEST(an_installation_is_identified_by_its_content) {
    InstallFacilityRequest one;
    one.facility = make_facility();
    one.facility.digest = Digest{};
    InstallFacilityRequest two = one;
    two.facility.assets.front().healthy = false;
    MC_CHECK(!(intent_digest_of(one) == intent_digest_of(two)));
    // What the caller filled in does not matter.
    InstallFacilityRequest filled = one;
    filled.facility.finalize();
    MC_CHECK(intent_digest_of(one) == intent_digest_of(filled));
}
MC_TEST_MAIN()
