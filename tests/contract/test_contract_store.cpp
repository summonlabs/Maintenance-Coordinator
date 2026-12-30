// Maintenance Coordinator - DCCP Physical Fleet Lifecycle
// The durable ledger: what was acknowledged is read back, and nothing the store
// writes keeps it from being opened again.

#include "contract/world.hpp"
#include "process.hpp"

#include <atomic>
#include <thread>

using namespace mc;            // NOLINT(google-build-using-namespace)
using namespace mc::contract;  // NOLINT(google-build-using-namespace)

namespace {

StoreOptions options_for(const std::filesystem::path& directory) {
    StoreOptions options;
    options.directory = directory;
    return options;
}

std::unique_ptr<Store> open_store(const StoreOptions& options) {
    auto opened = Store::open(options);
    MC_REQUIRE_OK(opened);
    return std::move(opened).value();
}

Transaction facility_transaction(std::uint64_t epoch) {
    Transaction transaction;
    transaction.facility = make_facility(epoch);
    return transaction;
}

PlanRecord plan_record(const char* name) {
    const FacilitySnapshot facility = make_facility();
    PlanRecord record;
    record.plan.id = plan_id(name);
    record.plan.revision = Revision::from_value(1U);
    record.plan.reason = "contract";
    record.plan.requested_by = "operator-1";
    record.plan.scope = rack_scope();
    record.plan.window = fixture_window();
    record.plan.facility_epoch = facility.facility_epoch;
    record.plan.control_epoch = facility.control_epoch;
    record.plan.policy_generation = facility.policy_generation;
    record.plan.dependency_generation = facility.dependency_generation;
    record.plan.capacity_generation = facility.capacity_generation;
    record.plan.topology_generation = facility.topology_generation;
    record.plan.maintenance_generation = facility.maintenance_generation;
    record.plan.policy_digest = facility.policy.compute_digest();
    record.plan.dependency_digest = facility.dependency_digest;
    record.created_at = mid_window();
    record.updated_at = mid_window();
    record.finalize();
    return record;
}

Transaction plan_transaction(const char* name) {
    Transaction transaction;
    transaction.plan = plan_record(name);
    return transaction;
}

// Refuses every write into one byte of the journal while it lives.
class BlockedByte {
public:
    BlockedByte(const std::filesystem::path& path, std::uint64_t offset) {
        handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        range_.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFULL);
        range_.OffsetHigh = static_cast<DWORD>(offset >> 32U);
        held_ = handle_ != INVALID_HANDLE_VALUE &&
                LockFileEx(handle_, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range_) != 0;
    }
    BlockedByte(const BlockedByte&) = delete;
    BlockedByte& operator=(const BlockedByte&) = delete;
    ~BlockedByte() {
        if (held_) {
            UnlockFileEx(handle_, 0, 1, 0, &range_);
        }
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
    }
    [[nodiscard]] bool held() const noexcept { return held_; }

private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
    OVERLAPPED range_{};
    bool held_{false};
};

}  // namespace

MC_TEST(a_committed_transaction_survives_a_restart) {
    const auto directory = make_temp_dir("store-plain");
    MC_REQUIRE_OK(open_store(options_for(directory))->commit(facility_transaction(1)));
    MC_CHECK(open_store(options_for(directory))->cached_ledger().facility.has_value());
}

MC_TEST(a_retried_installation_is_answered_after_a_restart) {
    const auto directory = make_temp_dir("store-install");
    InstallFacilityRequest request;
    request.facility = make_facility();
    request.header.attempt = attempt_id("install-1");
    request.header.intent_digest = intent_digest_of(request);
    ManualClock clock(mid_window());
    CommitSequence sequence;
    {
        auto store = open_store(options_for(directory));
        Coordinator coordinator(*store, clock);
        auto installed = coordinator.install_facility(request);
        MC_REQUIRE_OK(installed);
        sequence = installed.value().mutation.sequence;
    }
    auto store = open_store(options_for(directory));
    Coordinator coordinator(*store, clock);
    auto retried = coordinator.install_facility(request);
    MC_REQUIRE_OK(retried);
    MC_CHECK(retried.value().mutation.replayed);
    MC_CHECK(retried.value().mutation.sequence == sequence);
}

MC_TEST(a_transaction_keeps_the_plan_and_the_facility) {
    const auto directory = make_temp_dir("store-both");
    {
        auto store = open_store(options_for(directory));
        Transaction both = plan_transaction("plan-1");
        both.facility = make_facility(7);
        MC_REQUIRE_OK(store->commit(both));
        MC_REQUIRE(store->cached_ledger().facility.has_value());
    }
    auto store = open_store(options_for(directory));
    MC_CHECK(store->cached_ledger().find_plan(plan_id("plan-1")) != nullptr);
    MC_REQUIRE(store->cached_ledger().facility.has_value());
    MC_CHECK_EQ(store->cached_ledger().facility->facility_epoch.value(), 7ULL);
}

MC_TEST(a_failed_append_leaves_nothing_behind) {
    // A twin store tells where the commit record of the second transaction begins.
    const auto twin_directory = make_temp_dir("store-append-twin");
    std::uint64_t commit_offset = 0;
    {
        auto twin = open_store(options_for(twin_directory));
        MC_REQUIRE_OK(twin->commit(facility_transaction(1)));
        MC_REQUIRE_OK(twin->commit(facility_transaction(2)));
        auto entries = twin->audit();
        MC_REQUIRE_OK(entries);
        commit_offset = entries.value().back().offset;
    }
    const auto directory = make_temp_dir("store-append");
    {
        auto store = open_store(options_for(directory));
        MC_REQUIRE_OK(store->commit(facility_transaction(1)));
        {
            const BlockedByte blocked(directory / "journal.mcl", commit_offset);
            MC_REQUIRE(blocked.held());
            MC_CHECK_CODE(store->commit(facility_transaction(2)), ErrorCode::IoError);
        }
        MC_CHECK_EQ(store->cached_ledger().sequence.value(), 1ULL);
        MC_REQUIRE_OK(store->commit(facility_transaction(2)));
    }
    auto store = open_store(options_for(directory));
    MC_CHECK_EQ(store->cached_ledger().sequence.value(), 2ULL);
    MC_CHECK_EQ(store->cached_ledger().facility->facility_epoch.value(), 2ULL);
}

MC_TEST(a_record_that_could_not_be_read_back_is_refused) {
    const auto directory = make_temp_dir("store-limit");
    StoreOptions options = options_for(directory);
    options.max_record_bytes = 1200U;
    {
        auto store = open_store(options);
        MC_REQUIRE_OK(store->commit(plan_transaction("plan-1")));
        Transaction large = facility_transaction(1);
        large.facility->incidents.resize(8);
        for (std::size_t index = 0; index < large.facility->incidents.size(); ++index) {
            IncidentRecord& incident = large.facility->incidents[index];
            incident.id = IncidentId::parse("incident-" + std::to_string(index)).value();
            incident.targets = {target(TargetKind::Rack, "rack-01")};
            incident.summary = std::string(200U, 'x');
        }
        large.facility->finalize();
        MC_CHECK_CODE(store->commit(large), ErrorCode::LimitExceeded);
        Transaction invalid = plan_transaction("plan-2");
        invalid.plan->plan.reason.clear();
        MC_CHECK_CODE(store->commit(invalid), ErrorCode::InvalidArgument);
        MC_REQUIRE_OK(store->commit(plan_transaction("plan-3")));
    }
    auto store = open_store(options);
    MC_CHECK_EQ(store->cached_ledger().plans.size(), static_cast<std::size_t>(2));
}

MC_TEST(a_ledger_larger_than_one_record_can_be_compacted) {
    const auto directory = make_temp_dir("store-compact");
    StoreOptions options = options_for(directory);
    options.max_record_bytes = 1200U;
    {
        auto store = open_store(options);
        for (const char* name : {"plan-1", "plan-2", "plan-3", "plan-4"}) {
            MC_REQUIRE_OK(store->commit(plan_transaction(name)));
        }
        MC_REQUIRE_OK(store->compact());
    }
    auto store = open_store(options);
    MC_CHECK_EQ(store->cached_ledger().plans.size(), static_cast<std::size_t>(4));
}

MC_TEST(what_the_snapshot_holds_is_not_replayed) {
    const auto directory = make_temp_dir("store-replay");
    {
        auto store = open_store(options_for(directory));
        MC_REQUIRE_OK(store->commit(facility_transaction(1)));
        MC_REQUIRE_OK(store->commit(facility_transaction(2)));
        const std::string journal = read_file(directory / "journal.mcl");
        MC_REQUIRE_OK(store->compact());
        store.reset();
        // The state a crash between the publication and the truncation leaves.
        write_file(directory / "journal.mcl", journal);
    }
    auto store = open_store(options_for(directory));
    MC_CHECK_EQ(store->recovery().journal_records_replayed, 0ULL);
    MC_CHECK_EQ(store->cached_ledger().sequence.value(), 2ULL);
}

MC_TEST(every_writing_process_is_an_incarnation_of_its_own) {
    const auto directory = make_temp_dir("store-incarnation");
    IncarnationId last;
    for (std::uint64_t round = 1; round <= 4; ++round) {
        auto store = open_store(options_for(directory));
        MC_CHECK(store->recovery().prior_incarnation == last);
        MC_CHECK(last < store->recovery().current_incarnation);
        last = store->recovery().current_incarnation;
        MC_REQUIRE_OK(store->commit(facility_transaction(round)));
        if (round == 2) {
            MC_REQUIRE_OK(store->compact());
        }
    }
}

MC_TEST(a_store_works_in_a_folder_of_any_name) {
    const auto directory = make_temp_dir("store-names") / std::filesystem::path(u8"\u5009\u5eab-\u0416");
    {
        auto store = open_store(options_for(directory));
        MC_REQUIRE_OK(store->commit(facility_transaction(1)));
        MC_REQUIRE_OK(store->compact());
        MC_CHECK_CODE(Store::open(options_for(directory)), ErrorCode::LockHeld);
    }
    MC_CHECK_EQ(open_store(options_for(directory))->cached_ledger().sequence.value(), 1ULL);
}

MC_TEST(a_reader_beside_a_compaction_never_goes_back) {
    // The files of a real writer after each commit, and after each compaction.
    struct Round {
        std::string journal;
        std::string snapshot;
        std::uint64_t sequence{0};
    };
    const auto directory = make_temp_dir("store-reader");
    std::vector<Round> rounds;
    {
        StoreOptions preparing = options_for(directory);
        preparing.fsync = false;
        auto store = open_store(preparing);
        // A ledger of some size, so that loading the snapshot takes its time.
        for (int number = 1; number <= 100; ++number) {
            MC_REQUIRE_OK(store->commit(plan_transaction(("plan-" + std::to_string(number)).c_str())));
        }
        for (std::uint64_t round = 1; round <= 300; ++round) {
            Round next;
            MC_REQUIRE_OK(store->commit(facility_transaction((2U * round) - 1U)));
            MC_REQUIRE_OK(store->commit(facility_transaction(2U * round)));
            next.journal = read_file(directory / "journal.mcl");
            MC_REQUIRE_OK(store->compact());
            next.snapshot = read_file(directory / "snapshot.mcs");
            next.sequence = store->cached_ledger().sequence.value();
            rounds.push_back(std::move(next));
        }
    }
    const auto replace = [&directory](const char* name, const std::string& text) {
        const auto staged = directory / (std::string(name) + ".next");
        write_file(staged, text);
        for (int attempt = 0; attempt < 5000; ++attempt) {
            if (MoveFileExW(staged.c_str(), (directory / name).c_str(), MOVEFILE_REPLACE_EXISTING) != 0) {
                return true;
            }
            Sleep(1);
        }
        return false;
    };
    MC_REQUIRE(replace("snapshot.mcs", rounds.front().snapshot));
    MC_REQUIRE(replace("journal.mcl", std::string()));
    std::atomic<std::uint64_t> published{rounds.front().sequence};
    std::atomic<bool> stop{false};
    std::atomic<int> went_back{0};
    std::atomic<int> refused{0};
    const auto read = [&] {
        StoreOptions reading = options_for(directory);
        reading.read_only = true;
        while (!stop.load()) {
            const std::uint64_t floor = published.load();
            auto opened = Store::open(reading);
            if (!opened.ok()) {
                refused.fetch_add(1);
            } else if (opened.value()->cached_ledger().sequence.value() < floor) {
                went_back.fetch_add(1);
            }
        }
    };
    std::thread one(read);
    std::thread two(read);
    bool written = true;
    for (std::size_t index = 1; index < rounds.size() && written; ++index) {
        written = replace("journal.mcl", rounds[index].journal);
        published.store(rounds[index].sequence);
        written = written && replace("snapshot.mcs", rounds[index].snapshot) && replace("journal.mcl", std::string());
    }
    stop.store(true);
    one.join();
    two.join();
    MC_CHECK(written);
    MC_CHECK_EQ(went_back.load(), 0);
    MC_CHECK_EQ(refused.load(), 0);
}
MC_TEST_MAIN()
