#include "core.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using namespace lsched;

namespace {
const Config defaults;
const Observations kernel{0, true, true, true};

void edges()
{
    Request full{Class::job, gib, 12};
    const Request short_job{Class::job, gib, 2, 20 * second, 0, true};
    const Request blocker{Class::job, gib, 10, 60 * second, 0, true};
    std::vector<Reservation> live{{1, blocker, State::running, 60 * second}};
    std::vector<Waiter> wait{{2, full, 1, 30, true, false}, {3, short_job, 0, 0, true, false}};
    const auto backfill = decide(defaults, live, wait, 3, kernel);
    assert(backfill.action == Decision::grant && backfill.drain == (Drain{2, 60 * second}));
    live.push_back({3, short_job, State::running, 26 * second});
    const auto with_backfill = decide(defaults, live, wait, 2, kernel, backfill.drain);
    assert(with_backfill.drain == backfill.drain);
    live.erase(live.begin()); // Early exit can move the projection forward.
    assert(decide(defaults, live, wait, 2, kernel, backfill.drain).drain == (Drain{2, 26 * second}));

    live = {{1, blocker, State::uncertain, 60 * second}};
    const auto lost = decide(defaults, live, wait, 3, kernel, backfill.drain);
    assert(lost.action == Decision::grant && !lost.drain);
    wait[0].request = Request{Class::baseline, gib, 1, 60 * second};
    wait[0].baseline_grant = true;
    assert(decide(defaults, live, wait, 3, kernel).action == Decision::grant);
    live.clear();
    assert(decide(defaults, live, wait, 2, kernel).action == Decision::grant);
    wait[0].baseline_grant = false;
    assert(decide(defaults, live, wait, 3, kernel).action == Decision::grant);
    wait[0].request = full;
    wait[0].eligible = false;
    assert(decide(defaults, live, wait, 3, kernel).action == Decision::grant);
}

void run(unsigned seed)
{
    std::mt19937 rng(seed);
    auto pick = [&](unsigned n) { return rng() % n; };
    Config cfg;
    cfg.timing = 1 + (seed % 2);
    std::vector<Reservation> live;
    std::vector<Waiter> wait;
    Id id = 0;
    Tick now = 0;
    std::optional<Drain> drain;
    std::vector<unsigned> trace;
    const unsigned steps = 50 + pick(1951);
    const unsigned lanes = 1 + pick(12);
    auto check = [&](bool condition) {
        if (condition) return;
        std::fprintf(stderr, "seed=%u trace:", seed);
        for (auto entry : trace) std::fprintf(stderr, " %u", entry);
        std::fputc('\n', stderr);
        std::abort();
    };
    for (unsigned step = 0; step < steps; ++step) {
        now += second * (1 + pick(61));
        const auto op = pick(12);
        trace.push_back(op);
        if (op <= 4 && wait.size() < 100) {
            const Class kind = static_cast<Class>(seed % 4 == 0 ? 0 :
                pick(4) == 0 ? pick(3) : seed % 3);
            const std::uint64_t sizes[]{gib / 10, 6 * gib - 1, 6 * gib, 6 * gib + 1,
                                         16 * gib - 1, 16 * gib, 16 * gib + 1};
            Request q{kind, pick(2) ? sizes[pick(7)] : (1 + pick(160)) * gib / 10,
                      static_cast<unsigned>(1 + pick(13))};
            q.limit = kind == Class::job && pick(2) ? 0 : (1 + pick(15)) * 60 * second;
            q.covered = pick(5) != 0;
            id += 1 + pick(4);
            wait.push_back({id, q, static_cast<unsigned>(pick(lanes)), 0, true, pick(2) == 0});
        } else if (op == 5 && !live.empty()) {
            live.erase(live.begin() + pick(static_cast<unsigned>(live.size())));
        } else if (op == 6 && !live.empty()) {
            live[pick(static_cast<unsigned>(live.size()))].state = State::uncertain;
        } else if (!wait.empty()) {
            auto& w = wait[pick(static_cast<unsigned>(wait.size()))];
            if (op == 7) w.eligible = false;
            if (op == 8) w.eligible = true;
            if (op == 9) w.rank = static_cast<unsigned>(pick(lanes));
            if (op == 10) w.baseline_grant = !w.baseline_grant;
        }
        if (wait.empty()) continue;
        const Observations obs{now, pick(9) != 0, pick(9) != 0, pick(23) != 0};
        std::shuffle(wait.begin(), wait.end(), rng);
        const auto who = wait.front();
        const auto d = decide(cfg, live, wait, who.id, obs, drain);
        auto permuted = wait;
        std::shuffle(permuted.begin(), permuted.end(), rng);
        std::shuffle(live.begin(), live.end(), rng);
        check(d == decide(cfg, live, permuted, who.id, obs, drain));
        drain = d.drain;
        if (d.action != Decision::grant) continue;
        check(obs.store_ok && obs.pressure_normal && obs.disk_ok && who.eligible && valid(cfg, who.request));
        check(who.request.kind != Class::baseline || (who.baseline_grant && live.empty()));
        const auto end = who.request.limit && who.request.covered
            ? std::optional(now + who.request.limit + cfg.teardown) : std::nullopt;
        if (drain) check(end && *end < drain->start);
        live.push_back({who.id, who.request, State::running, end});
        Totals t;
        for (const auto& r : live) if (charged(r.state)) add(t, cfg, r.request);
        check(t.bytes <= cfg.bytes && t.cpu <= cfg.cpu && t.large <= 1 && t.timing <= cfg.timing);
        check(!t.baseline || t.jobs == 1);
        wait.erase(wait.begin());
        for (auto& w : wait) if (w.eligible && w.age < 30) ++w.age;
    }
}
}

int main()
{
    edges();
    for (unsigned seed = 0; seed < 256; ++seed) run(seed);
    std::puts("core: 256 fixed seeds and focused EASY cases passed");
}
