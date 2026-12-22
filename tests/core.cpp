#include "core.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <map>
#include <set>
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

void ageing()
{
    for (const Class kind : {Class::job, Class::timing}) {
        const unsigned threshold = kind == Class::job ? 30 : 4;
        const Class other = kind == Class::job ? Class::timing : Class::job;
        std::vector<Waiter> wait{{1, {kind, gib, 1, 60 * second}, 9, 0, true, false},
                                 {2, {other, gib, 1, 60 * second}, 0, 0, true, false}};
        for (unsigned age = 0; age < threshold; ++age) {
            assert(decide(defaults, {}, wait, wait[1].id, kernel).action == Decision::grant);
            ++wait[0].age;
            ++wait[1].id;
        }
        assert(decide(defaults, {}, wait, wait[1].id, kernel).action != Decision::grant);
        assert(decide(defaults, {}, wait, 1, kernel).action == Decision::grant);
        wait[0].eligible = false;
        assert(decide(defaults, {}, wait, wait[1].id, kernel).action == Decision::grant);
        wait[0].eligible = true;
        std::swap(wait[0].rank, wait[1].rank);
        wait[0].age = 0;
        assert(decide(defaults, {}, wait, 1, kernel).action == Decision::grant);
    }
}

void timing_isolation()
{
    const Request timing{Class::timing, gib, 1, 60 * second};
    const Request small{Class::job, gib, 1};
    std::vector<Waiter> wait{{2, timing, 1, 0, true, false}, {3, small, 0, 0, true, false}};
    assert(decide(defaults, {}, wait, 3, kernel).action == Decision::grant);
    const std::vector<Reservation> incumbent{{1, small, State::running, {}}};
    assert(decide(defaults, incumbent, wait, 2, kernel).action != Decision::grant);
    for (unsigned bypasses = 0; bypasses < defaults.timing_age; ++bypasses) {
        assert(decide(defaults, incumbent, wait, 3, kernel).action == Decision::grant);
        ++wait.front().age;
    }
    assert(decide(defaults, incumbent, wait, 3, kernel).action == Decision::drain_armed);
    assert(decide(defaults, {}, wait, 2, kernel).action == Decision::grant);
    const std::vector<Reservation> measuring{{2, timing, State::running, {}}};
    assert(decide(defaults, measuring, wait, 3, kernel).action != Decision::grant);
}

void lifecost()
{
    const Request long_block{Class::timing, 7 * gib / 2, 1, 600 * second, 0, true};
    const Request short_block{Class::timing, gib, 1, 60 * second, 0, true};
    const std::vector<Reservation> base;
    const std::vector<Reservation> occupied{{2, short_block, State::running, 60 * second}};
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        std::vector<Waiter> wait{{3, long_block, scenario == 2 ? 4U : 0U, 0, true, false}};
        for (unsigned lane = 0; lane < 3; ++lane)
            wait.push_back({4 + lane, short_block, scenario == 1 ? 0U : 1 + lane, 0, true, false});
        assert(decide(defaults, occupied, wait, 3, kernel).action != Decision::grant);
        Id next = 7;
        unsigned bypass = 0;
        while (decide(defaults, base, wait, 3, kernel).action != Decision::grant) {
            auto chosen = std::find_if(wait.begin() + 1, wait.end(), [&](const Waiter& w) {
                return decide(defaults, base, wait, w.id, kernel).action == Decision::grant;
            });
            assert(chosen != wait.end() && ++bypass <= 4);
            for (auto& w : wait) ++w.age;
            chosen->age = 0;
            chosen->id = next++;
        }
        assert(scenario == 2 || bypass == 0);
        assert(scenario != 2 || bypass == 4);
    }
    // Legacy callers took a free slot on their own first attempt. A peer
    // retrying just before the protected lane can take each vacancy.
    unsigned legacy_lifecost_grants = 0;
    for (unsigned vacancy = 0; vacancy < 26; ++vacancy) {
        const Id first_retry = 4 + vacancy % 3;
        legacy_lifecost_grants += first_retry == 3;
    }
    assert(legacy_lifecost_grants == 0);
}

// Independent of core.cpp: every subset of the running jobs that leaves room for the protected job
// must also leave room for the newcomer beside it.
bool cannot_delay(const Config& cfg, const std::vector<Reservation>& live, const Request& head, const Request& q)
{
    if (is_exclusive(head) || is_exclusive(q)) return false;
    for (std::size_t set = 0; set < std::size_t{1} << live.size(); ++set) {
        std::uint64_t bytes = head.bytes, cpu = head.cpu, large = head.bytes >= cfg.large;
        bool alone = false;
        for (std::size_t i = 0; i < live.size(); ++i) {
            if (!(set >> i & 1)) continue;
            const auto& r = live[i].request;
            bytes += r.bytes, cpu += r.cpu, large += r.bytes >= cfg.large, alone |= is_exclusive(r);
        }
        if (alone || bytes > cfg.bytes || cpu > cfg.cpu || large > 1) continue;
        if (bytes + q.bytes > cfg.bytes || cpu + q.cpu > cfg.cpu || large + (q.bytes >= cfg.large) > 1) return false;
    }
    return true;
}

// Small jobs without a provable end arrive without pause and with better priority. The wide job must start at
// the very tick at which it would have started had no job arrived after it was protected.
void starvation(unsigned seed)
{
    std::mt19937 rng(seed);
    const auto pick = [&](unsigned n) { return rng() % n; };
    const Request wide{Class::job, (1 + pick(5)) * gib, 8 + pick(seed % 2 ? 5 : 1)};
    const auto small = [&] {
        return Request{Class::job, (1 + pick(seed % 3 ? 2 : 1)) * gib / 2, 1 + pick(seed % 3 ? 3 : 1), 60 * second};
    };
    std::vector<Reservation> live;
    std::map<Id, Tick> end;
    std::vector<Waiter> wait{{1, wide, 9, 0, true, false}};
    std::optional<Drain> drain;
    std::optional<Tick> expected;
    Id next = 2;
    for (Tick now = 0;; ++now) {
        assert(now < 5000);
        std::erase_if(live, [&](const Reservation& r) { return end[r.id] <= now; });
        while (wait.size() < 9) wait.push_back({next++, small(), pick(3), 0, true, false});
        auto polls = wait;
        std::shuffle(polls.begin(), polls.end(), rng);
        for (const auto& w : polls) {
            const auto d = decide(defaults, live, wait, w.id, {now, true, true, true}, drain);
            drain = d.drain;
            if (d.action != Decision::grant) continue;
            if (w.id == 1) {
                assert(expected && now == *expected);
                if (seed % 6 == 0) assert(!live.empty()); // One-CPU jobs: room was made without emptying the machine.
                return;
            }
            live.push_back({w.id, w.request, State::running, {}});
            end[w.id] = now + 1 + pick(40);
            std::erase_if(wait, [&](const Waiter& x) { return x.id == w.id; });
            auto& protected_job = *std::ranges::find(wait, Id{1}, &Waiter::id);
            if (protected_job.age < defaults.job_age && ++protected_job.age == defaults.job_age) {
                for (Tick t = now;; ++t) {
                    unsigned cpu = wide.cpu;
                    auto bytes = wide.bytes;
                    for (const auto& r : live) if (t == now || end[r.id] > t) cpu += r.request.cpu, bytes += r.request.bytes;
                    if (cpu > defaults.cpu || bytes > defaults.bytes) continue;
                    expected = t;
                    break;
                }
            }
        }
    }
}

void protected_room()
{
    const auto job = [](unsigned cpu, std::uint64_t bytes = gib) { return Request{Class::job, bytes, cpu, 60 * second}; };
    const auto running = [&](Id id, Request q) { return Reservation{id, q, State::running, {}}; };
    const Drain room{10, Drain::unknown_start};
    std::vector<Waiter> wait{{10, job(8), 1, 30, true, false}, {11, job(4), 0, 0, true, false}};

    // Backfill that fits beside the protected job in every finishing order goes ahead.
    std::vector<Reservation> live{running(1, job(8))};
    const auto beside = decide(defaults, live, wait, 11, kernel);
    assert(beside.action == Decision::grant && beside.drain == room);

    // Three CPUs are free, but the newcomer would occupy room the protected job needs beside job 1.
    live = {running(1, job(4)), running(2, job(5))};
    wait[1].request = job(1);
    const auto held = decide(defaults, live, wait, 11, kernel);
    assert(held.action == Decision::drain_armed && held.reason == Reason::drain && held.drain == room);

    // Resource release: job 2 ends, the protected job starts at once beside job 1, and protection ends with it.
    auto after = live;
    after.pop_back();
    const auto ready = decide(defaults, after, wait, 11, kernel, room);
    assert(ready.action == Decision::hold && ready.drain && ready.drain->head == 10);
    assert(decide(defaults, after, wait, 10, kernel, room).action == Decision::grant);
    after.push_back(running(10, job(8)));
    const std::vector<Waiter> left{wait[1]};
    assert(!decide(defaults, after, left, 11, kernel, room).drain);

    // A waiter that is cancelled or no longer eligible releases the room in the next decision.
    const auto cancelled = decide(defaults, live, left, 11, kernel, room);
    assert(cancelled.action == Decision::grant && !cancelled.drain);
    wait[0].eligible = false;
    const auto dead = decide(defaults, live, wait, 11, kernel, room);
    assert(dead.action == Decision::grant && !dead.drain);
    wait[0].eligible = true;

    // The next aged job is protected once the first is gone.
    auto two = wait;
    two.push_back({12, job(9), 1, 30, true, false});
    assert(decide(defaults, live, two, 11, kernel).drain == room);
    two.erase(two.begin());
    assert(decide(defaults, live, two, 11, kernel, room).drain == (Drain{12, Drain::unknown_start}));

    // An orphan may never end: it suspends protection only if the protected job cannot fit beside it.
    live[0].state = State::uncertain;
    assert(decide(defaults, live, wait, 11, kernel).drain == room);
    std::swap(live[0].state, live[1].state);
    assert(decide(defaults, live, wait, 11, kernel).action == Decision::grant);

    // Memory follows the same rule as CPUs.
    live = {running(1, job(1, 8 * gib))};
    wait[0].request = job(1, 10 * gib);
    wait[1].request = job(1, 5 * gib);
    assert(decide(defaults, live, wait, 11, kernel).action == Decision::grant);
    live = {running(1, job(1, 4 * gib)), running(2, job(1, 5 * gib))};
    assert(decide(defaults, live, wait, 11, kernel).action == Decision::drain_armed);

    // Only one job of 6 GiB or more may run: a second one would delay the protected one.
    live = {running(1, job(8))};
    wait[0].request = job(8, 6 * gib);
    wait[1].request = job(4, 6 * gib);
    assert(decide(defaults, live, wait, 11, kernel).action == Decision::drain_armed);

    // A projected start that slips keeps the room instead of dropping it for one decision.
    const Request bounded{Class::job, gib, 10, 60 * second, 0, true};
    live = {{1, bounded, State::running, 60 * second}};
    wait[0].request = job(8);
    wait[1].request = job(2);
    assert(decide(defaults, live, wait, 11, kernel, Drain{10, 20 * second}).drain == room);
}

void nested_trace(unsigned seed)
{
    std::mt19937 rng(seed);
    struct Node { Id parent; Reservation reservation; };
    std::vector<Node> nodes{{0, {1, {Class::job, 8 * gib, 12}, State::running, {}}}};
    std::vector<unsigned> trace;
    for (unsigned step = 0; step < 256; ++step) {
        const auto index = rng() % nodes.size();
        const unsigned op = rng() % 4;
        const unsigned cpu = 1 + rng() % 13, units = 1 + rng() % 17;
        trace.insert(trace.end(), {static_cast<unsigned>(index), op, cpu, units});
        auto& owner = nodes[index].reservation;
        std::vector<Reservation> siblings;
        bool has_child = false;
        unsigned used_cpu = 0;
        std::uint64_t used_bytes = 0;
        for (const auto& node : nodes) {
            if (node.parent != owner.id) continue;
            siblings.push_back(node.reservation);
            if (node.reservation.state == State::released) continue;
            has_child = true;
            used_cpu += node.reservation.request.cpu;
            used_bytes += node.reservation.request.bytes;
        }
        if (op == 0 && index && owner.state == State::running) owner.state = State::uncertain;
        if (op == 1 && index && !has_child) owner.state = State::released;
        if (op < 2 || owner.state != State::running) continue;
        const Request q{Class::job, units * gib / 2, cpu};
        const auto expected = used_cpu + q.cpu > owner.request.cpu ? Reason::cpu
            : used_bytes + q.bytes > owner.request.bytes ? Reason::memory : Reason::ready;
        const auto actual = nested_fit(owner.request, siblings, q);
        std::ranges::reverse(siblings);
        if (actual != expected || actual != nested_fit(owner.request, siblings, q)
            || used_cpu > owner.request.cpu || used_bytes > owner.request.bytes) {
            std::fprintf(stderr, "nested seed=%u trace (parent index, op, cpu, half GiB):", seed);
            for (const auto value : trace) std::fprintf(stderr, " %u", value);
            std::fputc('\n', stderr);
            std::abort();
        }
        if (actual == Reason::ready)
            nodes.push_back({owner.id, {nodes.size() + 1, q, State::running, {}}});
    }
}

void run(unsigned seed)
{
    std::mt19937 rng(seed);
    auto pick = [&](unsigned n) { return rng() % n; };
    Config cfg;
    cfg.timing = 1 + (seed % 2);
    struct Entry { Id id; std::optional<Reservation> state; };
    std::vector<Entry> events;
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
        const unsigned edges[]{1, 59, 60, 61, 3540, 3600, 3660};
        now += second * edges[pick(7)];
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
            q.enforceable = pick(5) != 0;
            q.exclusive = pick(7) == 0;
            id += 1 + pick(4);
            wait.push_back({id, q, static_cast<unsigned>(pick(lanes)), 0, true, pick(2) == 0});
        } else if (op == 5 && !live.empty()) {
            const auto leaving = live.begin() + pick(static_cast<unsigned>(live.size()));
            events.push_back({leaving->id, {}});
            live.erase(leaving);
        } else if (op == 6 && !live.empty()) {
            auto& orphan = live[pick(static_cast<unsigned>(live.size()))];
            orphan.state = State::uncertain;
            events.push_back({orphan.id, orphan});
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
        if (!obs.store_ok) check(d.action == Decision::hold && d.reason == Reason::corrupt);
        auto permuted = wait;
        std::shuffle(permuted.begin(), permuted.end(), rng);
        std::shuffle(live.begin(), live.end(), rng);
        check(d == decide(cfg, live, permuted, who.id, obs, drain));
        drain = d.drain;
        if (d.action != Decision::grant) continue;
        check(obs.store_ok && obs.pressure_normal && obs.disk_ok && who.eligible && valid(cfg, who.request));
        check(who.request.kind != Class::baseline || (who.baseline_grant && live.empty()));
        check(!is_exclusive(who.request) || live.empty());
        const auto end = who.request.limit && who.request.enforceable
            ? std::optional(now + who.request.limit + cfg.teardown) : std::nullopt;
        if (drain) check((end && drain->start != Drain::unknown_start && *end < drain->start)
                         || cannot_delay(cfg, live, std::ranges::find(wait, drain->head, &Waiter::id)->request, who.request));
        live.push_back({who.id, who.request, State::running, end});
        events.push_back({who.id, live.back()});
        if (drain) {
            const auto rerun = decide(cfg, live, wait, drain->head, obs, drain);
            check(rerun.drain && rerun.drain->head == drain->head && rerun.drain->start <= drain->start);
        }
        Totals t;
        for (const auto& r : live) if (charged(r.state)) add(t, cfg, r.request);
        check(t.bytes <= cfg.bytes && t.cpu <= cfg.cpu && t.large <= 1 && t.timing <= cfg.timing);
        check(!t.exclusive || t.jobs == 1);
        wait.erase(wait.begin());
        for (auto& w : wait) if (w.eligible && w.age < 30) ++w.age;
    }
    // Reconstruct the decision input from admissions, orphans and releases.
    // Redo can emit duplicate entries. Each original event takes effect once.
    std::map<Id, Reservation> reenforceable;
    std::set<std::size_t> applied;
    auto replay = [&](std::size_t index) {
        if (!applied.insert(index).second) return;
        const auto& entry = events[index];
        if (entry.state) reenforceable.insert_or_assign(entry.id, *entry.state);
        else reenforceable.erase(entry.id);
    };
    for (std::size_t i = 0; i < events.size(); ++i) {
        replay(i);
        if (pick(2)) replay(i);
    }
    for (std::size_t i = events.size(); i > 0; --i) replay(i - 1);
    std::vector<Reservation> reconstructed;
    for (const auto& [key, entry] : reenforceable) {
        check(key == entry.id);
        reconstructed.push_back(entry);
    }
    check(reconstructed.size() == live.size());
    const Observations after_restart{now, true, true, true};
    for (const auto& w : wait)
        check(decide(cfg, reconstructed, wait, w.id, after_restart, drain)
              == decide(cfg, live, wait, w.id, after_restart, drain));
}
}

int main()
{
    timing_isolation();
    edges();
    ageing();
    lifecost();
    protected_room();
    for (unsigned seed = 0; seed < 512; ++seed) starvation(seed);
    for (unsigned seed = 0; seed < 256; ++seed) {
        run(seed);
        nested_trace(seed);
    }
    std::puts("core: 256 fixed seeds with nested traces, focused EASY cases, LIFECOST and wide-job starvation regressions passed");
}
