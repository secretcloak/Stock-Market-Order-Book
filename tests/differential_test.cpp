// Differential/fuzz test: random operation sequences are applied in lockstep
// to OrderBook (reference), FastOrderBook (optimized) and an independent
// brute-force oracle, and the full observable state of all three is compared
// after every single operation. See fuzz_core.h for what is compared and how
// the workloads are generated.
//
// Usage:
//   differential_test [--profile NAME|all] [--seeds N] [--ops M] [--start S]
//                     [--seed X] [-v] [--full-scan] [--time-budget SEC]
//   differential_test <seeds> [<ops>]          (legacy form: all profiles)
//
//   --profile     one profile (see --list) or all (default)
//   --seeds N     N seeds per profile (profiles marked "few seeds" run
//                 ceil(N / divisor)); default: each profile's CI size
//   --ops M       operations per seed; default: each profile's CI size
//   --start S     seed index base: seed #s is splitmix64(S + s); default 1.
//                 The ORDERBOOK_FUZZ_START environment variable overrides it.
//   --seed X      run exactly one seed X (as printed by a failure)
//   -v            print every operation (use with --seed to debug a failure)
//   --full-scan   run the O(levels) invariant scan after every operation
//   --time-budget stop starting new seeds after SEC seconds (still exit 0)
//   --list        list the profiles
//
// Exit codes: 0 all seeds passed, 1 a divergence was found, 2 usage error.
// On failure it prints
//   FAIL seed=<X> profile=<p> op#<i> <op> <reason>
//   replay: differential_test --profile <p> --ops <M> --seed <X> -v

#include "fuzz_core.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace {

std::optional<std::string> environmentVariable(const char* name) {
#if defined(_MSC_VER)
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, name) != 0 || value == nullptr) return std::nullopt;
    std::string result(value);
    std::free(value);
    return result;
#else
    const char* value = std::getenv(name);
    if (value == nullptr) return std::nullopt;
    return std::string(value);
#endif
}

bool parseUnsigned(const std::string& s, uint64_t& out) {
    if (s.empty() || s.size() > 20) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (v > (UINT64_MAX - digit) / 10) return false;
        v = v * 10 + digit;
    }
    out = v;
    return true;
}

bool parsePositiveInt(const std::string& s, int& out) {
    uint64_t v = 0;
    if (!parseUnsigned(s, v) || v == 0 || v > 1'000'000'000ULL) return false;
    out = static_cast<int>(v);
    return true;
}

void printUsage(std::ostream& os) {
    os << "usage: differential_test [--profile NAME|all] [--seeds N] [--ops M] [--start S] [--seed X] [-v]\n"
          "                         [--full-scan] [--time-budget SEC] [--list]\n"
          "       differential_test <seeds> [<ops>]\n";
}

void printProfiles() {
    for (const fuzz::Profile& p : fuzz::profiles()) {
        std::printf("  %-10s %-52s CI size %d x %d%s\n", p.name, p.about, p.defaultSeeds, p.defaultOps,
                    p.seedDivisor > 1 ? "  (few seeds)" : "");
    }
}

// The oracle's own checks must be able to fail: feed checkReportBalances
// reports that do and do not add up, and require it to reject the bad ones.
bool selfTestOracleChecks() {
    using fuzz::ExecutionReport;
    using fuzz::ExecutionStatus;
    auto rejects = [](const ExecutionReport& r, fuzz::Quantity base) {
        try {
            fuzz::checkReportBalances(r, base, "self-test");
        } catch (const fuzz::Divergence&) {
            return true;
        }
        return false;
    };
    const fuzz::Quantity big = std::numeric_limits<fuzz::Quantity>::max();
    const bool ok =
        !rejects(ExecutionReport{1, ExecutionStatus::PartiallyFilled, 3, 7, 0}, 10)
        && !rejects(ExecutionReport{1, ExecutionStatus::Canceled, 4, 0, 6}, 10)
        && !rejects(ExecutionReport{}, 10)                                              // None: nothing to check
        && rejects(ExecutionReport{1, ExecutionStatus::Filled, 10, 0, 1}, 10)           // one unit too many
        && rejects(ExecutionReport{1, ExecutionStatus::Canceled, 2, 0, 7}, 10)          // one unit missing
        && rejects(ExecutionReport{1, ExecutionStatus::PartiallyFilled, 11, 0, big}, 10) // wraps to 10
        && rejects(ExecutionReport{1, ExecutionStatus::Resting, 0, big, 11}, 10);       // wraps to 10
    if (!ok) std::cerr << "differential test: the oracle's ExecutionReport balance check is broken\n";
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    if (!selfTestOracleChecks()) return 1;
    std::string profileName = "all";
    std::optional<int> seedsArg, opsArg;
    uint64_t start = 1;
    std::optional<uint64_t> onlySeed;
    bool verbose = false, fullScan = false;
    double timeBudget = 0.0;

    std::vector<std::string> args(argv + 1, argv + argc);
    size_t positional = 0;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto value = [&](std::string& out) {
            if (i + 1 >= args.size()) return false;
            out = args[++i];
            return true;
        };
        std::string v;
        int n = 0;
        uint64_t u = 0;
        if (a == "--profile") {
            if (!value(v) || (v != "all" && fuzz::findProfile(v) == nullptr)) {
                std::cerr << "unknown or missing profile name\n";
                printUsage(std::cerr);
                return 2;
            }
            profileName = v;
        } else if (a == "--seeds") {
            if (!value(v) || !parsePositiveInt(v, n)) { printUsage(std::cerr); return 2; }
            seedsArg = n;
        } else if (a == "--ops") {
            if (!value(v) || !parsePositiveInt(v, n)) { printUsage(std::cerr); return 2; }
            opsArg = n;
        } else if (a == "--start") {
            if (!value(v) || !parseUnsigned(v, u)) { printUsage(std::cerr); return 2; }
            start = u;
        } else if (a == "--seed") {
            if (!value(v) || !parseUnsigned(v, u)) { printUsage(std::cerr); return 2; }
            onlySeed = u;
        } else if (a == "--time-budget") {
            if (!value(v) || !parseUnsigned(v, u)) { printUsage(std::cerr); return 2; }
            timeBudget = static_cast<double>(u);
        } else if (a == "-v" || a == "--verbose") {
            verbose = true;
        } else if (a == "--full-scan") {
            fullScan = true;
        } else if (a == "--list") {
            printProfiles();
            return 0;
        } else if (a == "-h" || a == "--help") {
            printUsage(std::cout);
            printProfiles();
            return 0;
        } else if (positional < 2 && parsePositiveInt(a, n)) {
            (positional == 0 ? seedsArg : opsArg) = n; // legacy: <seeds> [<ops>]
            ++positional;
        } else {
            std::cerr << "unknown argument '" << a << "'\n";
            printUsage(std::cerr);
            return 2;
        }
    }
    if (auto env = environmentVariable("ORDERBOOK_FUZZ_START")) {
        uint64_t u = 0;
        if (!parseUnsigned(*env, u)) {
            std::cerr << "ORDERBOOK_FUZZ_START must be an unsigned integer\n";
            return 2;
        }
        start = u;
    }

    using Clock = std::chrono::steady_clock;
    const auto runStart = Clock::now();
    auto elapsed = [&] { return std::chrono::duration<double>(Clock::now() - runStart).count(); };

    int failedSeeds = 0;
    long long totalOps = 0;
    bool budgetHit = false;

    for (const fuzz::Profile& p : fuzz::profiles()) {
        if (profileName != "all" && profileName != p.name) continue;

        fuzz::RunConfig cfg;
        cfg.ops = opsArg ? *opsArg : p.defaultOps;
        cfg.verbose = verbose;
        cfg.fullScanEveryOp = fullScan;
        const int seeds = onlySeed ? 1
                          : seedsArg ? (*seedsArg + p.seedDivisor - 1) / p.seedDivisor
                                     : p.defaultSeeds;

        fuzz::Stats st;
        int profileFailures = 0;
        const double profileStart = elapsed();
        for (int s = 0; s < seeds; ++s) {
            if (timeBudget > 0 && elapsed() > timeBudget) {
                budgetHit = true;
                break;
            }
            const uint64_t seed = onlySeed ? *onlySeed : fuzz::splitmix64(start + static_cast<uint64_t>(s));
            int opIndex = -1;
            fuzz::Op op;
            std::string reason;
            try {
                fuzz::runSeed(seed, p, cfg, st, opIndex, op);
                continue;
            } catch (const fuzz::Divergence& d) {
                reason = d.what();
            } catch (const std::exception& e) {
                reason = std::string("unexpected exception: ") + e.what();
            }
            ++profileFailures;
            if (profileFailures <= 3) {
                std::cerr << "FAIL seed=" << seed << " profile=" << p.name << " op#" << opIndex << " "
                          << fuzz::describe(op) << " " << reason << "\n"
                          << "  replay: differential_test --profile " << p.name << " --ops " << cfg.ops
                          << " --seed " << seed << " -v\n";
            }
        }
        std::printf("%-10s seeds=%lld ops/seed=%d ops=%lld trades=%lld rejects=%lld (overflow=%lld domain=%lld) "
                    "fokKills=%lld postRejected=%lld/%lld modifies=%lld (missed=%lld traded=%lld) maxResting=%zu "
                    "maxQueue=%zu failedSeeds=%d (%.1fs)\n",
                    p.name, st.seeds + profileFailures, cfg.ops, st.ops, st.trades, st.rejects, st.overflowRejects,
                    st.domainRejects, st.fokKills, st.postOnlyRejects, st.postOnlyOrders, st.modifies,
                    st.modifyMisses, st.modifyTrades, st.maxResting, st.maxQueue, profileFailures,
                    elapsed() - profileStart);
        std::fflush(stdout);
        failedSeeds += profileFailures;
        totalOps += st.ops;
    }

    if (budgetHit) std::printf("time budget of %.0fs reached; remaining seeds skipped\n", timeBudget);
    if (failedSeeds == 0) {
        std::printf("differential test: %lld ops, every engine matched the oracle (%.1fs)\n", totalOps, elapsed());
        return 0;
    }
    std::printf("differential test: %d seed(s) diverged\n", failedSeeds);
    return 1;
}
