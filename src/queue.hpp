#pragma once

#include "state.hpp"

#include <map>
#include <ostream>

namespace lsched {
struct Handle {
    Id id;
    Fd token;
};
struct Health {
    Identity guard, front;
    bool alive = false, front_alive = false, enforcing = false;
    bool survivors = false;
    std::optional<double> measured_cpu;
};
using HealthMap = std::map<Id, Health>;
struct Evaluation {
    Decision decision;
    std::optional<Record> reservation;
    Fd token;
};

Handle enqueue(Store&, Record);
bool cancel_waiting(Store&, Id);
Evaluation evaluate(Store&, Id, const HealthMap&, bool disk, bool pressure, Tick sampled);
std::vector<Record> live(Store&, bool& valid);
std::vector<Record> reservations(Store&);
void advance(Store&, Record&, std::string_view event_type = {}, std::string_view detail = {});
bool retire(Store&, Record&, Fd& exclusive, std::string_view proof);
void recover(Store&, const HealthMap&, std::vector<Record>&);
void queue_report(Store&, const HealthMap&, std::ostream&, bool raw = false);
}
