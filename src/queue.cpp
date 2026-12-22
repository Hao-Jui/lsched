#include "queue.hpp"
#include "accounting.hpp"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <set>
#include <sstream>
#include <sys/file.h>
#include <unistd.h>

namespace lsched {
namespace {
constexpr Tick stale = 60 * second;
constexpr Tick lifetime = 3600 * second;
constexpr auto unlisted = std::numeric_limits<unsigned>::max();

std::string memory(std::uint64_t bytes)
{
    char text[32];
    if (bytes < gib) std::snprintf(text, sizeof text, "%lluM", static_cast<unsigned long long>(bytes >> 20));
    else std::snprintf(text, sizeof text, "%.1fG", static_cast<double>(bytes) / gib);
    return text;
}

std::string duration(Tick t)
{
    const auto s = t / second;
    char text[32];
    if (s >= 3600) std::snprintf(text, sizeof text, "%lld:%02lld:%02lld", static_cast<long long>(s / 3600),
                                 static_cast<long long>(s / 60 % 60), static_cast<long long>(s % 60));
    else std::snprintf(text, sizeof text, "%lld:%02lld", static_cast<long long>(s / 60), static_cast<long long>(s % 60));
    return text;
}

// Left-aligned text columns, right-aligned numeric ones; the last column is never padded.
void table(std::ostream& out, const std::vector<std::vector<std::string>>& rows, const std::set<std::size_t>& right)
{
    std::vector<std::size_t> width(rows.front().size());
    for (const auto& row : rows)
        for (std::size_t c = 0; c < row.size(); ++c) width[c] = std::max(width[c], row[c].size());
    for (const auto& row : rows) {
        std::string line;
        for (std::size_t c = 0; c < row.size(); ++c) {
            const auto pad = std::string(width[c] - row[c].size(), ' ');
            if (c + 1 == row.size()) line += right.count(c) ? pad + row[c] : row[c];
            else line += (right.count(c) ? pad + row[c] : row[c] + pad) + "  ";
        }
        while (!line.empty() && line.back() == ' ') line.pop_back();
        out << line << '\n';
    }
}

struct Priority {
    std::map<std::string, unsigned> ranks;
    std::set<std::string> baseline;

    unsigned rank(const std::string& lane) const
    {
        const auto it = ranks.find(lane);
        return it == ranks.end() ? unlisted : it->second;
    }
};

Priority priorities(const Store& store)
{
    Priority p;
    try {
        std::istringstream lines(read_file(store.root / "priority.txt"));
        for (std::string line; std::getline(lines, line);) {
            std::istringstream fields(line);
            std::string a, b, extra;
            if (!(fields >> a) || a.starts_with('#')) continue;
            if (fields >> b) {
                if (a != "baseline" || !safe_label(b) || (fields >> extra)) return {};
                p.baseline.insert(b);
            } else {
                if (!safe_label(a)) return {};
                p.ranks.emplace(a, p.ranks.size());
            }
        }
    } catch (const std::system_error& e) {
        if (e.code().value() != ENOENT) return {};
    } catch (const std::runtime_error&) {
        return {};
    }
    return p;
}

std::vector<Record> waiters(Store& store, Tick time)
{
    std::vector<Record> result;
    for (const auto id : store.ids("waiting")) {
        auto r = store.read("waiting", id);
        const auto path = store.root / key("waiting", id) / "token";
        auto unheld = token(path, LOCK_EX);
        if (!r.ticket && (unheld || r.boot != store.boot || time - r.heartbeat >= stale)) {
            r.ticket = r.boot != store.boot ? 1 : std::min(time, r.heartbeat + stale);
            ++r.revision;
            store.commit({update("waiting", r), event(r, "TICKET", "waiter-dead-or-stale")});
        }
        if (r.ticket && unheld && (r.boot != store.boot || time - r.ticket >= lifetime)) {
            store.commit({relocate("waiting", "retired/wait", r.id)});
            continue;
        }
        result.push_back(std::move(r));
    }
    return result;
}

bool matches(const Record& a, const Record& b)
{
    const auto& x = a.request;
    const auto& y = b.request;
    return a.lane == b.lane && a.label == b.label && a.command == b.command
        && x.kind == y.kind && x.bytes == y.bytes && x.cpu == y.cpu
        && x.limit == y.limit && x.estimate == y.estimate && is_exclusive(x) == is_exclusive(y)
        && a.coverage == b.coverage;
}

std::optional<Drain> prior(const Store& store)
{
    try {
        std::istringstream in(read_file(store.root / "drain"));
        Drain d{};
        std::string boot, extra;
        if (!(in >> boot >> d.head >> d.start) || (in >> extra) || !safe_label(boot)
            || d.start < 0 || ((!d.head) != (!d.start))) throw std::runtime_error("malformed drain");
        if (boot == store.boot && d.head) return d;
    } catch (const std::system_error& e) {
        if (e.code().value() != ENOENT) throw;
    }
    return {};
}
Change drain_change(const Store& store, std::optional<Drain> d)
{
    return {Change::write, "drain", store.boot + " " + std::to_string(d ? d->head : 0)
        + " " + std::to_string(d ? d->start : 0) + "\n"};
}
}

Handle enqueue(Store& store, Record request)
{
    const auto lease = store.lock();
    const auto time = now();
    for (auto r : waiters(store, time)) {
        if (r.lane != request.lane || r.label != request.label) continue;
        if (!r.ticket || !matches(r, request)) throw std::runtime_error("waiting label already in use");
        auto fd = token(store.root / key("waiting", r.id) / "token", LOCK_EX);
        if (!fd) throw std::runtime_error("ticket owner still holds its token");
        r.ticket = 0;
        r.heartbeat = time;
        r.front = request.front;
        r.hold.clear();
        ++r.revision;
        store.commit({update("waiting", r), event(r, "REATTACH", "ticket")});
        return {r.id, std::move(fd)};
    }
    request.id = store.allocate();
    request.created = request.heartbeat = time;
    request.boot = store.boot;
    request.nonce = unique_nonce();
    request.uid = geteuid();
    auto fd = store.stage(request.id, request, LOCK_EX);
    fault("waiter-staged", store.root);
    store.commit({relocate("stage", "waiting", request.id), event(request, "ENQ", "queued")});
    return {request.id, std::move(fd)};
}

bool cancel_waiting(Store& store, Id id)
{
    // The caller holds the same transaction lock as admission.
    Record r;
    try {
        r = store.read("waiting", id);
    } catch (const std::system_error& e) {
        if (e.code().value() == ENOENT) return false;
        throw;
    }
    ++r.revision;
    std::vector changes{event(r, "CANCEL", "waiting job cancelled"), relocate("waiting", "retired/wait", id)};
    if (const auto drain = prior(store); drain && drain->head == id) changes.push_back(drain_change(store, {}));
    store.commit(changes);
    return true;
}

std::vector<Record> live(Store& store, bool& good)
{
    std::vector<Record> records;
    for (const Id id : store.ids("live")) {
        try {
            records.push_back(store.read("live", id));
        } catch (const std::runtime_error&) {
            good = false;
        }
    }
    return records;
}

std::vector<Record> reservations(Store& store)
{
    const auto lease = store.lock();
    bool good = true;
    return live(store, good);
}

void advance(Store& store, Record& r, std::string_view type, std::string_view detail)
{
    ++r.revision;
    std::vector<Change> changes{update("live", r)};
    if (!type.empty()) changes.push_back(event(r, type, detail));
    store.commit(changes);
}

bool retire(Store& store, Record& r, Fd& exclusive, std::string_view proof)
{
    if (!exclusive || !r.children.empty()) return false;
    std::vector<Change> changes;
    if (r.parent) {
        auto parent = store.read("live", r.parent);
        if (std::erase(parent.children, r.id) != 1) throw std::runtime_error("missing nested membership");
        ++parent.revision;
        changes.push_back(update("live", parent));
    }
    if (r.state != State::released) {
        r.note = proof;
        r.state = State::released;
        r.gate = Gate::closed;
        advance(store, r);
        fault("terminal", store.root);
    }
    changes.push_back(event(r, "END", r.note));
    changes.push_back(relocate("live", "retired/job", r.id));
    store.commit(changes);
    return true;
}

void recover(Store& store, const HealthMap& health, std::vector<Record>& records)
{
    for (auto it_record = records.rbegin(); it_record != records.rend(); ++it_record) {
        auto& r = *it_record;
        // A descendant may already have removed itself from this record.
        if (!r.children.empty()) r = store.read("live", r.id);
        const auto it = health.find(r.id);
        const bool witnessed = it != health.end() && it->second.guard == r.guard;
        const bool guard_alive = witnessed && it->second.alive && r.boot == store.boot;
        const bool front_alive = witnessed && it->second.front == r.front
            && it->second.front_alive && r.boot == store.boot;
        if ((guard_alive || (r.state == State::prelaunch && front_alive))
            && r.state != State::released) continue;
        Fd ex = token(store.root / key("live", r.id) / "token", LOCK_EX);
        if (r.state == State::released) {
            if (!retire(store, r, ex, r.note)) throw std::runtime_error("terminal token contention");
            continue;
        }
        if (ex && r.boot != store.boot && (r.coverage == Coverage::local || r.coverage == Coverage::leaf)
            && retire(store, r, ex, "verified different boot for a certified local command")) continue;
        if (ex && r.state == State::prelaunch && r.gate == Gate::sealed) {
            retire(store, r, ex, "start authorization never issued and staging token closed");
            continue;
        }
        if (!witnessed && r.boot == store.boot) continue;
        const bool known = (!ex || !r.children.empty() || (witnessed && it->second.survivors)) && r.boot == store.boot;
        const auto state = known ? State::accounted : State::uncertain;
        if (r.state != state) {
            r.state = state;
            r.gate = Gate::closed;
            r.note = known ? "supervisor lost with live ownership evidence" : "no complete termination proof";
            advance(store, r, "ORPHAN", r.note);
        }
    }
    std::erase_if(records, [](const Record& r) { return r.state == State::released; });
}

Evaluation evaluate(Store& store, Id id, const HealthMap& health, bool disk, bool pressure, Tick sampled)
{
    const auto lease = store.lock();
    const auto time = now();
    bool good = true;
    auto active = live(store, good);
    recover(store, health, active);
    auto pending = waiters(store, time);
    const auto priority = priorities(store);
    const auto previous = prior(store);
    std::vector<Reservation> reservations;
    std::vector<Waiter> wait;
    Record* self = nullptr;
    for (auto& r : pending) {
        if (r.id == id && !r.ticket) {
            self = &r;
            r.heartbeat = time;
            r.eligible = disk;
        }
        // The protected job keeps its room briefly after losing its launcher, so that a resubmission finds it.
        const bool present = !r.ticket || (previous && previous->head == r.id && time - r.ticket < stale);
        wait.push_back({r.id, r.request, priority.rank(r.lane), r.age,
                        r.eligible && present, priority.baseline.contains(r.lane)});
    }
    if (!self) return {{Decision::hold, Reason::missing, {}}, {}, Fd{}};
    if (time - sampled >= 2 * second)
        return {{Decision::hold, Reason::retry, {}}, {}, Fd{}};
    for (const auto& r : active) {
        if (r.parent) continue;
        const auto it = health.find(r.id);
        const bool enforcing = r.request.enforceable && r.boot == store.boot && r.deadline && r.deadline + store.config.teardown > time
            && it != health.end() && it->second.guard == r.guard && it->second.enforcing;
        reservations.push_back({r.id, r.request, r.state,
                                enforcing ? std::optional(r.deadline + store.config.teardown) : std::nullopt});
    }
    auto decision = decide(store.config, reservations, wait, id, {time, pressure, disk, good}, previous);
    std::vector<Change> changes;
    if (decision.drain != previous && decision.reason != Reason::disk && decision.reason != Reason::pressure
        && decision.reason != Reason::corrupt) changes.push_back(drain_change(store, decision.drain));
    if (!self || decision.action != Decision::grant) {
        if (self) {
            const auto reason = std::string(name(decision.reason));
            if (self->hold != reason) {
                self->hold = reason;
                ++self->revision;
                changes.push_back(event(*self, "HOLD", reason));
            }
            changes.push_back(update("waiting", *self));
        }
        store.commit(changes);
        return {decision, {}, Fd{}};
    }
    auto reservation = *self;
    reservation.state = State::prelaunch;
    reservation.deadline = reservation.request.limit ? time + reservation.request.limit : 0;
    if (is_exclusive(reservation.request) && reservation.request.kind != Class::baseline)
        reservation.wire_cpu = store.config.cpu;
    reservation.note = "start gate sealed";
    ++reservation.revision;
    auto fd = store.stage(id, reservation, LOCK_SH);
    fault("admission-staged", store.root);
    changes.push_back(relocate("stage", "live", id));
    changes.push_back(relocate("waiting", "retired/wait", id));
    changes.push_back(event(reservation, "ADMIT", totals_text(store.config, active)));
    for (auto& r : pending) {
        if (r.id == id || r.ticket || !r.eligible
            || (r.request.kind == Class::baseline && !priority.baseline.contains(r.lane))) continue;
        if (r.age < store.config.job_age) {
            ++r.age;
            changes.push_back(update("waiting", r));
        }
    }
    store.commit(changes);
    fault("admitted", store.root);
    return {decision, reservation, std::move(fd)};
}

void queue_report(Store& store, const HealthMap& health, std::ostream& out, bool raw)
{
    const auto lease = store.lock();
    const auto priority = priorities(store);
    bool good = true;
    auto records = live(store, good);
    recover(store, health, records);
    const auto measured = [&](const Record& r) -> std::optional<double> {
        const auto it = health.find(r.id);
        if (r.state == State::running && r.boot == store.boot && it != health.end()
            && it->second.guard == r.guard) return it->second.measured_cpu;
        return {};
    };
    double measured_total = 0;
    unsigned unmeasured = 0;
    for (const auto& r : records) {
        if (r.parent || !charged(r.state)) continue;
        if (const auto cpu = measured(r)) measured_total += *cpu;
        else ++unmeasured;
    }
    if (!raw) {
        const auto t = now();
        std::vector<std::vector<std::string>> rows{{"   ID", "STATE", "CLASS", "LANE", "NAME", "DECL", "USED", "MEM", "TIME", "LIMIT", "NOTE"}};
        for (const auto& r : records) {
            std::string note = r.parent ? "nested in " + std::to_string(r.parent) : "";
            if (!r.parent && is_exclusive(r.request)) note = "exclusive";
            if (r.state != State::running && r.state != State::prelaunch)
                note += (note.empty() ? "" : "; ") + r.note;
            rows.push_back({std::to_string(r.id), std::string(name(r.state)), std::string(name(r.request.kind)), r.lane,
                            r.label, std::to_string(r.request.cpu), cpu_cores(measured(r)), memory(r.request.bytes),
                            r.boot == store.boot ? duration(t - r.heartbeat) : "-",
                            r.request.limit ? duration(r.request.limit) : "-", note});
        }
        if (rows.size() > 1) table(out, rows, {0, 5, 6, 7, 8, 9});
        else out << "No live jobs.\n";
        if (!good) out << "State is corrupt: some live records are unreadable (run `lsched queue --raw`). New admissions are held.\n";
        rows = {{"   ID", "STATE", "CLASS", "LANE", "NAME", "CPU", "MEM", "PRIORITY", "AGE", "WAIT TIME", "WAITING FOR"}};
        for (const auto& r : waiters(store, t)) {
            const auto rank = priority.rank(r.lane);
            rows.push_back({std::to_string(r.id), r.ticket ? "TICKET" : "WAITING", std::string(name(r.request.kind)), r.lane,
                            r.label, std::to_string(r.request.cpu), memory(r.request.bytes),
                            rank == unlisted ? "-" : std::to_string(rank), std::to_string(r.age),
                            r.boot == store.boot ? duration((r.ticket ? r.ticket : t) - r.created) : "-", r.hold});
        }
        if (rows.size() > 1) { out << "\nQueued:\n"; table(out, rows, {0, 5, 6, 7, 8, 9}); }
        if (const auto d = prior(store)) {
            out << "\nHolding room for job " << d->head;
            if (d->start == Drain::unknown_start) out << ", waiting for running jobs to finish";
            else out << ", projected to start " << (d->start > t ? "in " + duration(d->start - t) : "now");
            out << ".\n";
        }
        Totals used;
        for (const auto& r : records)
            if (!r.parent && charged(r.state)) add(used, store.config, r.request);
        char mem_used[64];
        std::snprintf(mem_used, sizeof mem_used, "%.1f of %.1f GiB", static_cast<double>(used.bytes) / gib,
                      static_cast<double>(store.config.bytes) / gib);
        out << "\nReserved: " << used.cpu << " of " << store.config.cpu << " CPUs, " << mem_used << ", " << used.jobs
            << (used.jobs == 1 ? " job" : " jobs") << ", timing " << used.timing << " of " << store.config.timing;
        if (used.baseline) out << ", baseline " << used.baseline;
        out << ".\nMeasured: " << cpu_cores(measured_total) << " cores";
        if (unmeasured) out << " (" << unmeasured << " reservations unmeasured)";
        out << ".\n";
        return;
    }
    const auto line = [&](const Record& r, std::string_view code) {
        out << r.id << ' ' << code << ' ' << name(r.request.kind) << " lane=" << r.lane
            << " name=" << r.label << " cpu=" << r.request.cpu << " GiB="
            << static_cast<double>(r.request.bytes) / gib;
        if (!r.parent && is_exclusive(r.request)) out << " exclusive=1";
    };
    for (const auto& r : records) {
        line(r, name(r.state));
        if (r.parent) out << " nested_parent=" << r.parent;
        out << " guard=" << r.guard.pid << " launcher=" << r.launcher.pid
            << " roster=" << r.roster.size() << " coverage="
            << (r.coverage == Coverage::leaf ? "leaf" : r.coverage == Coverage::local ? "local" : r.coverage == Coverage::strict ? "strict" : "unknown")
            << " elapsed_s=" << (r.boot == store.boot ? (now() - r.heartbeat) / second : 0)
            << " used_cpu=" << cpu_cores(measured(r))
            << " reason=" << r.note << '\n';
    }
    if (!good) {
        for (const Id id : store.ids("live")) {
            try { store.read("live", id); }
            catch (const std::runtime_error&) { out << id << " ORPHAN-UNCERTAIN unreadable-record\n"; }
        }
        out << "HOLD corrupt-state\n";
    }
    const auto t = now();
    for (const auto& r : waiters(store, t)) {
        line(r, r.ticket ? "TICKET" : "WAITING");
        out << " priority=" << priority.rank(r.lane) << " age=" << r.age
            << " wait_s=" << (r.boot == store.boot ? ((r.ticket ? r.ticket : t) - r.created) / second : 0)
            << " reason=" << r.hold << '\n';
    }
    if (const auto d = prior(store)) out << "DRAIN head=" << d->head << " projected_tick=" << d->start << '\n';
    out << totals_text(store.config, records) << " measured_cpu=" << cpu_cores(measured_total)
        << " unmeasured_jobs=" << unmeasured << '\n';
}
}
