// Maintenance Coordinator - DCCP Physical Fleet Lifecycle
// The command line tool, as separate processes: a line typed again is a repetition
// while nothing changed, and a new question once something did.

#include "contract/world.hpp"
#include "process.hpp"

using namespace mc;            // NOLINT(google-build-using-namespace)
using namespace mc::contract;  // NOLINT(google-build-using-namespace)

namespace {

std::string utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::filesystem::path tool_path() {
    std::vector<wchar_t> buffer(4096, L'\0');
    const DWORD written = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    const std::filesystem::path self(std::wstring(buffer.data(), written));
    return self.parent_path().parent_path() / "tools" / "maintenance-coordinator" / "maintenance-coordinator.exe";
}

struct Run {
    std::uint32_t code{0};
    std::string text;
    [[nodiscard]] bool says(const std::string& part) const { return text.find(part) != std::string::npos; }
};

class Tool {
public:
    explicit Tool(const std::string& name, const std::filesystem::path& store = "store")
        : directory_(make_temp_dir(name)), store_(directory_ / store) {}

    Run run(std::vector<std::string> words) {
        words.insert(words.begin() + 1, {"--store", utf8(store_), "--json"});
        const auto output = directory_ / "out.json";
        Child child = Child::spawn_capturing(utf8(tool_path()), words, utf8(output));
        MC_REQUIRE(child.valid());
        Run result;
        result.code = child.wait();
        // The document is printed with one blank after every colon.
        for (const char letter : read_file(output)) {
            if (letter != ' ' || !result.text.ends_with(':')) {
                result.text.push_back(letter);
            }
        }
        return result;
    }

    Run ok(std::vector<std::string> words) {
        const std::string command = words.front();
        Run result = run(std::move(words));
        MC_CHECK_MSG(result.code == 0U, command + ": " + result.text.substr(0, 300));
        return result;
    }

    // A model of one rack; an incident on it is active, or is not.
    void install(int epoch, bool incident) {
        std::string model = R"JSON({"revision": 1, "facility_epoch": )JSON" + std::to_string(epoch) + R"JSON(,
 "policy_generation": 1, "dependency_generation": 1, "capacity_generation": 1, "topology_generation": 1,
 "maintenance_generation": 1, "control_epoch": 1, "observed_at": "2026-01-01T00:00:00Z",
 "policy": {"id": "policy-1", "revision": 1, "min_redundancy_margin_units": 0, "min_spare_capacity_units": 0,
  "min_power_headroom_milliwatts": 1, "min_cooling_headroom_units": 1, "approval_validity_hours": 8,
  "max_window_hours": 168, "max_concurrent_windows_per_rack": 1, "require_personnel_evidence": true,
  "require_dual_approval": false, "require_work_stop_evidence": true, "require_restoration_evidence": true},
 "assets": [{"id": "asset-01", "rack": "rack-01", "site": "site-a", "lifecycle": "in-service",
  "service_class": "standard", "lifecycle_generation": 1, "hardware_generation": 1, "firmware_generation": 1,
  "capacity_units": 1, "isolatable": true, "drainable": true, "healthy": true}],
 "power_domains": [{"id": "pd-a", "site": "site-a", "headroom": {"measured": true, "available_units": 20,
  "required_units": 5}, "interlocked": false, "interlock_reason": ""}],
 "incidents": [{"id": "i1", "targets": ["rack:rack-01"], "severity": "high", "active": )JSON" +
                            (incident ? "true" : "false") + R"JSON(, "hard_block": false, "summary": "water"}]})JSON";
        const auto path = directory_ / ("model-" + std::to_string(epoch) + ".json");
        write_file(path, model);
        ok({"install-facility", "--file", utf8(path)});
    }

    void propose(const char* activity) {
        ok({"propose", "--reason", "contract", "--requester", "operator-1", "--activity", activity, "--priority",
            "routine", "--risk", "high", "--target", "rack:rack-01", "--start", "2026-01-01T00:00:00Z", "--end",
            "2026-01-01T08:00:00Z"});
    }

private:
    std::filesystem::path directory_;
    std::filesystem::path store_;
};

const std::vector<std::string> kEvaluate{"evaluate", "--plan", "plan-000001", "--revision", "1", "--now",
                                         "2026-01-01T01:00:00Z"};

}  // namespace

MC_TEST(the_same_line_twice_applies_once) {
    Tool tool("tool-twice");
    tool.install(1, false);
    tool.propose("hardware-repair");
    MC_CHECK(tool.ok(kEvaluate).says("\"replayed\":false"));
    MC_CHECK(tool.ok(kEvaluate).says("\"replayed\":true"));
}

MC_TEST(a_changed_facility_is_evaluated_again) {
    Tool tool("tool-changed");
    tool.install(1, true);
    tool.propose("hardware-repair");
    MC_CHECK(tool.ok(kEvaluate).says("\"phase\":\"blocked\""));
    tool.install(2, false);
    const Run again = tool.ok(kEvaluate);
    MC_CHECK(again.says("\"replayed\":false"));
    MC_CHECK(again.says("\"phase\":\"evaluating\""));
    MC_CHECK(tool.ok(kEvaluate).says("\"replayed\":true"));
    tool.ok({"approve", "--plan", "plan-000001", "--revision", "2", "--approver", "approver-1", "--evidence", "cr-1",
             "--now", "2026-01-01T01:00:00Z"});
}

MC_TEST(an_exception_takes_effect_when_the_plan_is_evaluated_again) {
    Tool tool("tool-exception");
    tool.install(1, true);
    tool.propose("hardware-repair");
    MC_CHECK(tool.ok(kEvaluate).says("\"phase\":\"blocked\""));
    const std::vector<std::string> grant{"grant-exception", "--plan", "plan-000001", "--revision", "1", "--waive",
                                         "ActiveIncident", "--target", "rack:rack-01", "--grantor", "director-1",
                                         "--justification", "dry again", "--now", "2026-01-01T01:00:00Z",
                                         "--validity-hours"};
    std::vector<std::string> none = grant;
    none.push_back("0");
    MC_CHECK_EQ(tool.run(none).code, 1U);
    std::vector<std::string> two = grant;
    two.push_back("2");
    tool.ok(two);
    MC_CHECK(tool.ok(kEvaluate).says("\"phase\":\"evaluating\""));
}

MC_TEST(a_window_can_be_interrupted_more_than_once) {
    Tool tool("tool-recover");
    tool.install(1, false);
    tool.propose("inspection");
    const std::vector<std::string> plan{"--plan", "plan-000001", "--revision", "1", "--now", "2026-01-01T02:00:00Z"};
    const auto with_plan = [&plan](std::vector<std::string> words) {
        words.insert(words.end(), plan.begin(), plan.end());
        return words;
    };
    tool.ok(with_plan({"evaluate"}));
    tool.ok(with_plan({"approve", "--approver", "approver-1", "--evidence", "cr-1"}));
    tool.ok(with_plan({"derive-obligations"}));
    tool.ok(with_plan({"ingest", "--receipt", "r1", "--obligation", "obligation-1-personnel-on-site", "--kind",
                       "personnel-on-site-observed", "--authority", "operator", "--issuer", "operator-1",
                       "--sequence", "1", "--evidence", "badge"}));
    tool.ok(with_plan({"begin"}));
    const std::vector<std::string> recover{"recover", "--plan", "plan-000001", "--now", "2026-01-01T02:00:00Z"};
    MC_CHECK(tool.ok(recover).says("\"recovery_required\":true"));
    tool.ok(with_plan({"ingest", "--receipt", "r2", "--obligation", "obligation-2-maintenance-verified", "--kind",
                       "maintenance-verified-observed", "--authority", "dccp-plant", "--issuer", "plant-1",
                       "--sequence", "2", "--evidence", "walkdown"}));
    MC_CHECK(tool.ok({"show", "--plan", "plan-000001"}).says("\"recovery_required\":false"));
    MC_CHECK(tool.ok(recover).says("\"recovery_required\":true"));
}

MC_TEST(the_store_of_the_tool_may_have_any_name) {
    Tool tool("tool-names", std::filesystem::path(u8"\u5009\u5eab-\u0416"));
    MC_CHECK(tool.ok({"init"}).says("\xE5\x80\x89\xE5\xBA\xAB-\xD0\x96"));
    tool.install(1, false);
    tool.ok({"compact"});
    tool.ok({"list"});
}
MC_TEST_MAIN()
