#pragma once

#include "queue.hpp"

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
HealthMap observe(Store&);
bool deliver(Identity, int signal);
std::optional<Usage> usage(Identity);
Kernel kernel();
std::vector<Identity> discover(Identity launcher, const struct stat& token, bool& complete);
bool install_token(Fd&, const struct stat&);
bool token_inode(int, const struct stat&);
}
