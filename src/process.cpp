#include "process.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <map>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/sysctl.h>
#include <thread>
#include <unistd.h>

namespace lsched {
namespace {
// Darwin process identity and audit-token delivery from SCHEDCHECK's
// t3/probe_support.hpp, e5_signal.cpp and e6_identity.cpp.
std::optional<proc_bsdinfo> info(pid_t pid)
{
    proc_bsdinfo b{};
    if (pid < 2 || proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &b, sizeof b) != sizeof b) return {};
    return b;
}
bool possibly_live(pid_t pid)
{
    if (kill(pid, 0) && errno == ESRCH) return false;
    // getsid rejects zombies. Protected zombies can also lack libproc data.
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    kinfo_proc value{};
    std::size_t size = sizeof value;
    return sysctl(mib, 4, &value, &size, nullptr, 0)
        || (size != 0 && (size != sizeof value || value.kp_proc.p_stat != SZOMB));
}
Identity identity(const proc_bsdinfo& b)
{
    return {static_cast<pid_t>(b.pbi_pid), b.pbi_start_tvsec, b.pbi_start_tvusec};
}
bool current_token(Identity p, audit_token_t& audit)
{
    if (presence(p) != Presence::alive) return false;
    mach_port_t port = MACH_PORT_NULL;
    if (task_name_for_pid(mach_task_self(), p.pid, &port) != KERN_SUCCESS) return false;
    mach_msg_type_number_t n = TASK_AUDIT_TOKEN_COUNT;
    const auto rc = task_info(port, TASK_AUDIT_TOKEN, reinterpret_cast<task_info_t>(&audit), &n);
    mach_port_deallocate(mach_task_self(), port);
    return rc == KERN_SUCCESS && audit.val[5] == static_cast<unsigned>(p.pid)
        && presence(p) == Presence::alive;
}
bool matching_fd(pid_t pid, const struct stat& inode)
{
    vnode_fdinfo fd{};
    return proc_pidfdinfo(pid, token_fd, PROC_PIDFDVNODEINFO, &fd, sizeof fd) == sizeof fd
        && fd.pvi.vi_stat.vst_dev == static_cast<unsigned>(inode.st_dev)
        && fd.pvi.vi_stat.vst_ino == inode.st_ino;
}
}

Identity identity(pid_t pid)
{
    const auto b = info(pid);
    return b && b->pbi_uid == geteuid() && b->pbi_status != SZOMB ? identity(*b) : Identity{};
}

Presence presence(Identity p)
{
    if (p.pid < 2) return Presence::gone;
    const auto b = info(p.pid);
    if (!b) return possibly_live(p.pid) ? Presence::unknown : Presence::gone;
    if (identity(*b) != p || b->pbi_status == SZOMB) return Presence::gone;
    return b->pbi_uid == geteuid() ? Presence::alive : Presence::unknown;
}

HealthMap observe(Store& store, bool measure_cpu)
{
    const auto records = reservations(store);
    struct Sample {
        Tick tick;
        std::vector<std::pair<Identity, std::uint64_t>> cpu;
    };
    std::map<Id, Sample> samples;
    if (measure_cpu) {
        for (const auto& r : records) {
            if (r.state != State::running || r.boot != store.boot) continue;
            Sample sample{now(), {}};
            const auto collect = [&](Identity p) {
                if (const auto metrics = usage(p)) sample.cpu.emplace_back(p, metrics->cpu_ns);
            };
            for (const auto p : r.roster) collect(p);
            if (std::ranges::find(r.roster, r.launcher) == r.roster.end()) collect(r.launcher);
            if (!sample.cpu.empty()) samples.emplace(r.id, std::move(sample));
        }
        if (!samples.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    HealthMap result;
    for (const auto& r : records) {
        if (r.boot != store.boot) continue;
        Health h{};
        h.guard = r.guard;
        h.front = r.front;
        h.alive = presence(r.guard) == Presence::alive;
        h.front_alive = presence(r.front) == Presence::alive;
        if (h.alive) {
            const auto guard = info(r.guard.pid);
            h.enforcing = guard && identity(*guard) == r.guard && guard->pbi_status != SSTOP;
        }
        h.survivors = presence(r.launcher) == Presence::alive
            || std::ranges::any_of(r.roster, [](Identity p) { return presence(p) == Presence::alive; });
        if (const auto sample = samples.find(r.id); h.alive && sample != samples.end()) {
            const auto elapsed = now() - sample->second.tick;
            std::optional<std::uint64_t> cpu;
            for (const auto& [p, before] : sample->second.cpu) {
                if (const auto metrics = usage(p); metrics && metrics->cpu_ns >= before)
                    cpu = cpu.value_or(0) + metrics->cpu_ns - before;
            }
            if (cpu && elapsed > 0) h.measured_cpu = static_cast<double>(*cpu) / elapsed;
        }
        result[r.id] = h;
    }
    return result;
}

bool deliver(Identity p, int signal)
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        audit_token_t audit{};
        if (!current_token(p, audit)) continue;
#ifdef LSCHED_TESTING
        if (std::getenv("LSCHED_TEST_BAD_VERSION")) ++audit.val[7];
#endif
        const auto result = proc_signal_with_audittoken(&audit, signal);
        if (!result) return true;
        if (result != ESRCH) break;
    }
    return false;
}

std::optional<Usage> usage(Identity p)
{
    static const auto timebase = [] {
        mach_timebase_info_data_t info{};
        mach_timebase_info(&info);
        return info;
    }();
    rusage_info_v0 value{};
    if (!timebase.denom || presence(p) != Presence::alive
        || proc_pid_rusage(p.pid, RUSAGE_INFO_V0, reinterpret_cast<rusage_info_t*>(&value))
        || presence(p) != Presence::alive) return {};
    // libproc returns CPU time in Mach ticks. Scale before comparing with wall nanoseconds.
    const auto ticks = value.ri_user_time + value.ri_system_time;
    const auto ns = (ticks / timebase.denom) * timebase.numer
        + (ticks % timebase.denom) * timebase.numer / timebase.denom;
    return Usage{value.ri_phys_footprint, value.ri_resident_size, ns};
}

// Incumbent guard.cpp machine counters.
Kernel kernel()
{
    vm_statistics64_data_t stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const auto host = mach_host_self();
    const auto status = host_statistics64(host, HOST_VM_INFO64,
                                          reinterpret_cast<host_info64_t>(&stats), &count);
    mach_port_deallocate(mach_task_self(), host);
    int level = 0;
    size_t size = sizeof(level);
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &size, nullptr, 0)) level = 0;
    double load = 0;
    getloadavg(&load, 1);
    return {status == KERN_SUCCESS ? stats.swapouts : ~0ULL, level, load};
}

bool mpi_launcher(std::string_view program)
{
    const auto slash = program.rfind('/');
    if (slash != std::string_view::npos) program.remove_prefix(slash + 1);
    return program == "mpirun" || program == "mpiexec" || program == "orterun"
        || program == "prterun" || program == "prted" || program == "orted";
}

Scan discover(Identity launcher, const struct stat& inode, const std::map<pid_t, Identity>& roster)
{
    Scan scan;
    std::vector<pid_t> all(2048);
    int count = proc_listallpids(all.data(), static_cast<int>(all.size() * sizeof(pid_t)));
    while (count >= static_cast<int>(all.size()) && all.size() < 65'536) {
        all.resize(all.size() * 2);
        count = proc_listallpids(all.data(), static_cast<int>(all.size() * sizeof(pid_t)));
    }
    if (count <= 0 || count >= static_cast<int>(all.size())) scan.complete = false;
#ifdef LSCHED_TESTING
    if (const auto* hide = std::getenv("LSCHED_TEST_HIDE_PROCESSES")) {
        scan.complete = false;
        if (std::string_view(hide) == "once") unsetenv("LSCHED_TEST_HIDE_PROCESSES");
    }
#endif
    std::vector<proc_bsdinfo> candidates;
    std::map<pid_t, Identity> tree;
    const bool launcher_alive = presence(launcher) == Presence::alive;
    for (int i = 0; i < std::min(count, static_cast<int>(all.size())); ++i) {
        const auto pid = all[i];
        if (pid < 2 || pid == getpid()) continue;
        const auto b = info(pid);
        if (b && b->pbi_status == SZOMB) continue;
        const auto sid = getsid(pid);
        if (sid < 0 && possibly_live(pid)) scan.complete = false;
        const auto saved = roster.find(pid);
        if (!b) {
            // Darwin can hide BSD metadata for system services while still
            // exposing their session. Unidentified job actors fence closure.
            if ((sid == launcher.pid || saved != roster.end())
                && possibly_live(pid)) scan.complete = false;
            continue;
        }
        const bool in_session = sid == launcher.pid || b->pbi_pgid == static_cast<unsigned>(launcher.pid);
        scan.session_live |= in_session;
        const auto p = identity(*b);
        if (b->pbi_uid != geteuid()) {
            if (in_session) scan.complete = false;
            continue;
        }
        candidates.push_back(*b);
        if (p == launcher || (in_session && launcher_alive)
            || (saved != roster.end() && saved->second == p)
            || matching_fd(pid, inode)) tree.emplace(pid, p);
    }
    std::size_t before = 0;
    while (before != tree.size()) {
        before = tree.size();
        for (const auto& b : candidates) {
            const auto parent = tree.find(b.pbi_ppid);
            if (parent == tree.end()) continue;
            const auto p = identity(b);
            if (std::tie(parent->second.sec, parent->second.usec) <= std::tie(p.sec, p.usec))
                tree.emplace(p.pid, p);
        }
    }
    for (const auto& b : candidates) {
        const auto p = identity(b);
        if (!tree.contains(p.pid)) continue;
        const auto live = presence(p);
        if (live == Presence::unknown) scan.complete = false;
        if (live != Presence::alive) continue;
        scan.owned.push_back(p);
        scan.mpi |= mpi_launcher(b.pbi_comm) || mpi_launcher(b.pbi_name);
    }
    return scan;
}

bool token_inode(int fd, const struct stat& inode)
{
    struct stat actual{};
    return fstat(fd, &actual) == 0 && S_ISREG(actual.st_mode) && actual.st_nlink == 1
        && actual.st_dev == inode.st_dev && actual.st_ino == inode.st_ino;
}
bool install_token(Fd& fd, const struct stat& inode)
{
    if (fd.value == token_fd) {
        fd.value = -1;
    } else {
        if (fcntl(token_fd, F_GETFD) >= 0 && !token_inode(token_fd, inode)) return false;
        if (dup2(fd.value, token_fd) < 0) return false;
    }
    return fcntl(token_fd, F_SETFD, 0) == 0;
}
}
