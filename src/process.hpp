#pragma once

#include "queue.hpp"

#include <map>
#include <optional>
#include <sys/stat.h>

namespace lsched {
constexpr int token_fd = 71;
enum class Presence { gone, alive, unknown };
struct Kernel {
    std::uint64_t swapouts;
    int pressure;
    double load;
};
struct Usage {
    std::uint64_t footprint, rss, cpu_ns;
};

Identity identity(pid_t);
Presence presence(Identity);
HealthMap observe(Store&, bool measure_cpu = false);
bool deliver(Identity, int signal);
std::optional<Usage> usage(Identity);
Kernel kernel();
struct Scan {
    std::vector<Identity> owned;
    bool complete = true, session_live = false, mpi = false;
};
bool mpi_launcher(std::string_view program);
Scan discover(Identity launcher, const struct stat& token, const std::map<pid_t, Identity>& roster);
bool install_token(Fd&, const struct stat&);
bool token_inode(int, const struct stat&);
}
