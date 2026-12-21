#pragma once

#include "process.hpp"

namespace lsched {
void install_handlers();
bool interrupted();
int launch(Store&, Record, Fd, const std::string& disk, char* const argv[]);
int attach(char* const argv[]);
int run_nested(Record, const std::string& disk, char* const argv[], bool strict);
bool cancel(Store&, Id);
bool reconcile(Store&, Id, std::string_view);
Coverage coverage(const Store&, char* const argv[], bool strict);
}
