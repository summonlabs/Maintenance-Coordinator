// Maintenance Coordinator - DCCP Physical Fleet Lifecycle
// One plan and the commands that carry it through its window, for the contract
// cases.  Every command gets an attempt of its own.

#ifndef MC_CONTRACT_WORLD_HPP
#define MC_CONTRACT_WORLD_HPP

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "fixture.hpp"
#include "harness.hpp"
#include "mc_test.hpp"

namespace mc::contract {

using namespace mc::test;  // NOLINT(google-build-using-namespace)

inline MaintenanceScope scope_of(TargetKind kind, const char* name) {
    MaintenanceScope scope({target(kind, name)});
    scope.canonicalize();
    return scope;
}

class Window {
public:
    Window(Harness& harness, std::string name, MaintenanceScope scope,
           MaintenanceActivity activity = MaintenanceActivity::HardwareRepair)
        : harness_(&harness), name_(std::move(name)) {
        ProposeRequest request;
        request.reason = "contract window " + name_;
        request.requested_by = "operator-1";
        request.activity = activity;
        request.priority = PlanPriority::Elevated;
        request.risk = ServiceRiskClass::High;
        request.scope = std::move(scope);
        request.window = fixture_window();
        auto proposed = harness.coordinator().propose(harness.with_attempt(request, attempt()));
        MC_REQUIRE_OK(proposed);
        id = proposed.value().plan.plan.id;
        revision = proposed.value().plan.plan.revision;
    }

    [[nodiscard]] Result<CommandResult> evaluate() {
        EvaluateRequest request;
        request.plan = id;
        request.revision = revision;
        auto result = harness_->coordinator().evaluate(harness_->with_attempt(request, attempt()));
        if (result.ok()) {
            revision = result.value().plan.plan.revision;
        }
        return result;
    }

    [[nodiscard]] Result<CommandResult> approve() {
        ApproveRequest request;
        request.plan = id;
        request.revision = revision;
        request.approved_by = "approver-1";
        request.approval_evidence = "change-record-1";
        return harness_->coordinator().approve(harness_->with_attempt(request, attempt()));
    }

    [[nodiscard]] Result<CommandResult> derive() { return plain<DeriveObligationsRequest>(&Coordinator::derive_obligations); }
    [[nodiscard]] Result<CommandResult> begin() { return plain<BeginRequest>(&Coordinator::begin); }
    [[nodiscard]] Result<CommandResult> verify() { return plain<VerifyRequest>(&Coordinator::verify_restoration); }
    [[nodiscard]] Result<CommandResult> complete() { return plain<CompleteRequest>(&Coordinator::complete); }
    [[nodiscard]] Result<CommandResult> cancel() { return plain<CancelRequest>(&Coordinator::cancel); }

    [[nodiscard]] Result<CommandResult> recover() {
        RecoverRequest request;
        request.plan = id;
        return harness_->coordinator().recover(harness_->with_attempt(request, attempt()));
    }

    [[nodiscard]] Result<CommandResult> progress(ProgressKind kind) {
        RecordProgressRequest request;
        request.plan = id;
        request.revision = revision;
        request.kind = kind;
        request.note = "contract";
        return harness_->coordinator().record_progress(harness_->with_attempt(request, attempt()));
    }

    [[nodiscard]] Result<CommandResult> waive(ErrorCode condition, TargetRef where,
                                              std::int64_t validity = 24LL * kNanosPerHour) {
        GrantExceptionRequest request;
        request.plan = id;
        request.revision = revision;
        request.waived = {condition};
        request.targets = {std::move(where)};
        request.granted_by = "facility-director";
        request.justification = "contract";
        request.validity_nanos = validity;
        return harness_->coordinator().grant_exception(harness_->with_attempt(request, attempt()));
    }

    // Gives the first obligation of a kind the observation it asks for.
    [[nodiscard]] Result<CommandResult> observe(ObligationKind kind) {
        for (const auto& obligation : record().obligations.obligations) {
            if (obligation.kind == kind) {
                return observe(obligation);
            }
        }
        return fail(ErrorCode::UnknownObligation, "the plan has no obligation of this kind");
    }

    // Gives every obligation of a stage the observation it asks for.
    [[nodiscard]] Status observe_stage(ObligationStage stage) {
        for (const auto& obligation : record().obligations.obligations) {
            if (stage_of(obligation.kind) != stage) {
                continue;
            }
            if (auto result = observe(obligation); !result.ok()) {
                return result.status();
            }
        }
        return Status::success();
    }

    // Everything up to and including the start of the work.
    void start() {
        MC_REQUIRE_OK(evaluate());
        MC_REQUIRE_OK(approve());
        MC_REQUIRE_OK(derive());
        MC_REQUIRE_OK(observe_stage(ObligationStage::PreDrain));
        MC_REQUIRE_OK(observe_stage(ObligationStage::Isolation));
        MC_REQUIRE_OK(begin());
    }

    [[nodiscard]] PlanRecord record() const {
        ShowRequest request;
        request.plan = id;
        auto shown = harness_->coordinator().show(request);
        MC_REQUIRE_OK(shown);
        return shown.value().plan;
    }

    [[nodiscard]] Explanation explain() const {
        ExplainRequest request;
        request.plan = id;
        auto explained = harness_->coordinator().explain(request);
        MC_REQUIRE_OK(explained);
        MC_REQUIRE(explained.value().explanation.has_value());
        return *explained.value().explanation;
    }

    PlanId id;
    Revision revision;

private:
    template <typename Request>
    [[nodiscard]] Result<CommandResult> plain(Result<CommandResult> (Coordinator::*command)(const Request&)) {
        Request request;
        request.plan = id;
        request.revision = revision;
        return (harness_->coordinator().*command)(harness_->with_attempt(request, attempt()));
    }

    [[nodiscard]] Result<CommandResult> observe(const Obligation& obligation) {
        IngestReceiptRequest request;
        request.plan = id;
        request.revision = revision;
        request.receipt_id = receipt_id(("receipt-" + name_ + "-" + std::to_string(++sequence_)).c_str());
        request.obligation = obligation.id;
        request.kind = satisfying_receipt(obligation.kind);
        request.issuer_authority = obligation.authority;
        request.issuer = "authority-1";
        request.observation_sequence = ObservationSequence::from_value(sequence_);
        request.evidence = "observed for " + obligation.id.name();
        request.observed_at = mid_window();
        return harness_->coordinator().ingest_receipt(harness_->with_attempt(request, attempt()));
    }

    [[nodiscard]] std::string attempt() { return name_ + "-" + std::to_string(++attempts_); }

    Harness* harness_;
    std::string name_;
    std::uint64_t sequence_{0};
    std::uint64_t attempts_{0};
};

}  // namespace mc::contract

#endif  // MC_CONTRACT_WORLD_HPP
