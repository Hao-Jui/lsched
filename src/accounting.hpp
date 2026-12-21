#pragma once

#include "state.hpp"

#include <ostream>

namespace lsched {
Change event(const Record&, std::string_view type, std::string_view detail = {});
std::string cpu_cores(std::optional<double>);
std::string totals_text(const Config&, const std::vector<Record>&, Id except = 0);
void history(Store&, std::ostream&);
}
