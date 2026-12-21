#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace lsched {
using Id = std::uint64_t;
using Tick = std::int64_t;
constexpr Tick second = 1'000'000'000;
constexpr std::uint64_t gib = 1ULL << 30;

enum class Class { job, timing, baseline };
enum class State { waiting, prelaunch, running, accounted, uncertain, released };
enum class Reason {
    ready, missing, invalid, retry, disk, pressure, corrupt, unauthorized, exclusive,
    cpu, memory, large, priority, drain
};

struct Request {
    Class kind = Class::job;
    std::uint64_t bytes = gib;
    unsigned cpu = 1;
    Tick limit = 0;
    Tick estimate = 0;
    bool enforceable = false;
    bool exclusive = false;
};
struct Config {
    std::uint64_t bytes = 16 * gib;
    unsigned cpu = 12;
    unsigned timing = 1;
    std::uint64_t large = 6 * gib;
    unsigned timing_age = 4;
    unsigned job_age = 30;
    Tick teardown = 6 * second;
};
struct Reservation {
    Id id;
    Request request;
    State state;
    std::optional<Tick> enforceable_end;
};
struct Waiter {
    Id id;
    Request request;
    unsigned rank;
    unsigned age;
    bool eligible;
    bool baseline_grant;
};
struct Observations {
    Tick now;
    bool pressure_normal;
    bool disk_ok;
    bool store_ok;
};
struct Drain {
    static constexpr Tick unknown_start = INT64_MAX;
    Id head;
    Tick start;
    bool operator==(const Drain&) const = default;
};
struct Decision {
    enum Action { grant, hold, drain_armed } action;
    Reason reason;
    std::optional<Drain> drain;
    bool operator==(const Decision&) const = default;
};

struct Totals {
    std::uint64_t bytes = 0;
    unsigned cpu = 0;
    unsigned large = 0;
    unsigned timing = 0;
    unsigned baseline = 0;
    unsigned exclusive = 0;
    unsigned jobs = 0;
};

bool charged(State);
bool is_exclusive(const Request&);
bool valid(const Config&, const Request&);
void add(Totals&, const Config&, const Request&);
Reason nested_fit(const Request& parent, std::span<const Reservation> siblings, const Request& child);
std::string_view name(Class);
std::string_view name(State);
std::string_view name(Reason);

Decision decide(const Config&, std::span<const Reservation>,
                std::span<const Waiter>, Id contender,
                const Observations&, std::optional<Drain> previous = {});
}
