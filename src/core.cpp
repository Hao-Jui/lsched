#include "core.hpp"

#include <algorithm>
#include <limits>
#include <tuple>
#include <vector>

namespace lsched {
bool charged(State state)
{
    return state != State::waiting && state != State::released;
}

bool is_exclusive(const Request& q)
{
    return q.exclusive || q.kind == Class::timing || q.kind == Class::baseline;
}

bool valid(const Config& cfg, const Request& q)
{
    return (q.kind == Class::job || q.kind == Class::timing || q.kind == Class::baseline)
        && q.bytes && q.bytes <= cfg.bytes && q.cpu && q.cpu <= cfg.cpu
        && q.estimate >= 0 && q.limit >= 0
        && (q.kind == Class::job || (q.limit && q.limit <= 900 * second));
}

void add(Totals& t, const Config& cfg, const Request& q)
{
    t.bytes += std::min(q.bytes, std::numeric_limits<std::uint64_t>::max() - t.bytes);
    t.cpu += std::min(q.cpu, std::numeric_limits<unsigned>::max() - t.cpu);
    t.large += q.bytes >= cfg.large;
    t.timing += q.kind == Class::timing;
    t.baseline += q.kind == Class::baseline;
    t.exclusive += is_exclusive(q);
    ++t.jobs;
}

Reason nested_fit(const Request& parent, std::span<const Reservation> siblings, const Request& child)
{
    auto cpu = parent.cpu;
    auto bytes = parent.bytes;
    for (const auto& sibling : siblings) {
        if (!charged(sibling.state)) continue;
        cpu -= std::min(cpu, sibling.request.cpu);
        bytes -= std::min(bytes, sibling.request.bytes);
    }
    if (child.cpu > cpu) return Reason::cpu;
    if (child.bytes > bytes) return Reason::memory;
    return Reason::ready;
}

std::string_view name(Class value)
{
    switch (value) {
    case Class::job: return "job";
    case Class::timing: return "timing";
    case Class::baseline: return "baseline";
    }
    return "unknown";
}
std::string_view name(State value)
{
    switch (value) {
    case State::waiting: return "WAITING";
    case State::prelaunch: return "ADMITTED-PRELAUNCH";
    case State::running: return "RUNNING";
    case State::accounted: return "ORPHAN-ACCOUNTED";
    case State::uncertain: return "ORPHAN-UNCERTAIN";
    case State::released: return "RELEASED";
    }
    return "unknown";
}
std::string_view name(Reason value)
{
    switch (value) {
    case Reason::ready: return "ready";
    case Reason::missing: return "ineligible-waiter";
    case Reason::invalid: return "invalid-request";
    case Reason::retry: return "refresh-observations";
    case Reason::disk: return "disk";
    case Reason::pressure: return "memory-pressure";
    case Reason::corrupt: return "corrupt-state";
    case Reason::unauthorized: return "baseline-authorization";
    case Reason::exclusive: return "exclusive";
    case Reason::cpu: return "cpu";
    case Reason::memory: return "GiB";
    case Reason::large: return "two-jobs-at-least-6GiB";
    case Reason::priority: return "priority";
    case Reason::drain: return "drain";
    }
    return "unknown";
}

namespace {
Reason fits(const Config& cfg, const Totals& t, const Request& q)
{
    if (t.exclusive || (is_exclusive(q) && t.jobs)) return Reason::exclusive;
    if (t.cpu > cfg.cpu - q.cpu) return Reason::cpu;
    if (t.bytes > cfg.bytes - q.bytes) return Reason::memory;
    if (t.large && q.bytes >= cfg.large) return Reason::large;
    return Reason::ready;
}

bool mature(const Config& cfg, const Waiter& w)
{
    if (w.request.kind == Class::baseline) return true;
    return w.age >= (w.request.kind == Class::timing ? cfg.timing_age : cfg.job_age);
}

std::optional<Tick> projected(const Config& cfg, Totals totals,
                              std::span<const Reservation* const> deadlines,
                              const Request& q, Tick now)
{
    if (fits(cfg, totals, q) == Reason::ready) return now;
    for (std::size_t i = 0; i < deadlines.size();) {
        const Tick end = *deadlines[i]->enforceable_end;
        do {
            const auto& r = deadlines[i++]->request;
            totals.bytes -= r.bytes;
            totals.cpu -= r.cpu;
            totals.large -= r.bytes >= cfg.large;
            totals.timing -= r.kind == Class::timing;
            totals.baseline -= r.kind == Class::baseline;
            totals.exclusive -= is_exclusive(r);
            --totals.jobs;
        } while (i < deadlines.size() && deadlines[i]->enforceable_end == end);
        if (fits(cfg, totals, q) == Reason::ready) return end;
    }
    return {};
}

// True if q can start without ever delaying head: beside every set of running jobs that leaves room for head,
// q still fits as well. End times are not used, so an early or late finish cannot break it.
// `held` is the set examined so far; a set without room for head has no larger set with room.
bool leaves_room(const Config& cfg, std::span<const Request> running, const Totals& held,
                 const Request& head, const Request& q)
{
    if (fits(cfg, held, head) != Reason::ready) return true;
    auto beside = held;
    add(beside, cfg, head);
    if (fits(cfg, beside, q) != Reason::ready) return false;
    for (std::size_t i = 0; i < running.size(); ++i) {
        auto larger = held;
        add(larger, cfg, running[i]);
        if (!leaves_room(cfg, running.subspan(i + 1), larger, head, q)) return false;
    }
    return true;
}
}

Decision decide(const Config& cfg, std::span<const Reservation> reservations,
                std::span<const Waiter> waiters, Id contender,
                const Observations& obs, std::optional<Drain> previous)
{
    auto hold = [](Reason reason) { return Decision{Decision::hold, reason, {}}; };
    if (!obs.store_ok) return hold(Reason::corrupt);
    Totals totals, stuck; // stuck: jobs that may never end on their own
    std::vector<const Reservation*> deadlines;
    std::vector<Request> running;
    for (const auto& r : reservations) {
        if (!charged(r.state)) continue;
        if (!valid(cfg, r.request)) return hold(Reason::corrupt);
        add(totals, cfg, r.request);
        running.push_back(r.request);
        if (r.state == State::running && r.enforceable_end > obs.now)
            deadlines.push_back(&r);
        else if (r.state != State::prelaunch && (r.state != State::running
                 || (r.request.enforceable && r.request.limit))) add(stuck, cfg, r.request);
    }
    if (totals.bytes > cfg.bytes || totals.cpu > cfg.cpu || totals.large > 1
        || totals.timing > cfg.timing || (totals.baseline && totals.jobs != 1))
        return hold(Reason::corrupt);

    if (!obs.pressure_normal) return hold(Reason::pressure);
    if (!obs.disk_ok) return hold(Reason::disk);
    std::ranges::sort(deadlines, {}, [](const Reservation* r) { return *r->enforceable_end; });

    const Waiter* self = nullptr;
    const Waiter* head = nullptr;
    Tick start = 0;
    for (const auto& w : waiters) {
        if (w.id == contender) self = &w;
        if (!w.eligible || !valid(cfg, w.request)
            || (w.request.kind == Class::baseline && !w.baseline_grant)
            || !mature(cfg, w) || (head && head->id < w.id)) continue;
        auto time = projected(cfg, totals, deadlines, w.request, obs.now);
        const bool slipped = time && previous && previous->head == w.id && *time != obs.now
            && (*time > previous->start || previous->start <= obs.now);
        // Running jobs without a provable end still end. Hold room for the oldest mature waiter
        // unless jobs that may never end leave it none.
        if (!time || slipped) {
            if (fits(cfg, stuck, w.request) != Reason::ready) continue;
            time = Drain::unknown_start;
        }
        head = &w;
        start = *time;
    }

    if (head && start == obs.now) {
        if (head->id == contender) return {Decision::grant, Reason::ready, {}};
        return {Decision::hold, Reason::priority, Drain{head->id, start}};
    }
    const auto drain = head ? std::optional(Drain{head->id, start}) : std::nullopt;
    if (!self || !self->eligible) return {Decision::hold, Reason::missing, drain};
    if (!valid(cfg, self->request)) return {Decision::hold, Reason::invalid, drain};
    if (self->request.kind == Class::baseline && !self->baseline_grant)
        return {Decision::hold, Reason::unauthorized, drain};

    const Waiter* chosen = nullptr;
    for (const auto& w : waiters) {
        if (!w.eligible || !valid(cfg, w.request)
            || (w.request.kind == Class::baseline && !w.baseline_grant)
            || fits(cfg, totals, w.request) != Reason::ready) continue;
        if (head) {
            const bool ends_first = start != Drain::unknown_start && w.id > head->id && w.request.enforceable
                && w.request.limit && start - obs.now > cfg.teardown
                && w.request.limit < start - obs.now - cfg.teardown;
            if (!ends_first && !leaves_room(cfg, running, {}, head->request, w.request)) continue;
        }
        if (!chosen || std::tie(w.rank, w.id) < std::tie(chosen->rank, chosen->id)) chosen = &w;
    }
    if (chosen == self) return {Decision::grant, Reason::ready, drain};
    if (drain) return {Decision::drain_armed, Reason::drain, drain};
    const auto reason = fits(cfg, totals, self->request);
    return hold(reason == Reason::ready ? Reason::priority : reason);
}
}
