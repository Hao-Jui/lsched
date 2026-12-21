#include "guard.hpp"
#include "accounting.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <sstream>
#include <sys/file.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace lsched {
namespace {
constexpr auto footprint_cap = 10 * gib;
volatile std::sig_atomic_t stop_signal = 0;
constexpr std::string_view marker_key = "LSCHED_RESERVATION";

bool leaf(std::string_view program)
{
    return program == "/bin/sleep" || program == "/usr/bin/true" || program == "/usr/bin/false";
}

void on_signal(int sig) { stop_signal = sig; }

struct Pipe {
    Fd read, write;
    Pipe()
    {
        int fd[2];
        if (pipe(fd)) throw std::runtime_error("pipe failed");
        read = Fd(fd[0]);
        write = Fd(fd[1]);
        for (const int value : fd)
            if (fcntl(value, F_SETFD, FD_CLOEXEC) < 0) throw std::runtime_error("pipe CLOEXEC failed");
    }
};

bool receive(Fd& fd, char expected)
{
    char data = 0;
    ssize_t n = -1;
    do { n = ::read(fd.value, &data, 1); } while (n < 0 && errno == EINTR && !interrupted());
    fd.close();
    return n == 1 && data == expected;
}
bool send(Fd& fd, char value)
{
    const bool result = write(fd.value, &value, 1) == 1;
    fd.close();
    return result;
}

struct Marker {
    fs::path root;
    Id id = 0;
    std::string nonce;
    dev_t device = 0;
    ino_t inode = 0;
};
Marker marker()
{
    const char* raw = getenv(marker_key.data());
    if (!raw) throw std::runtime_error("reservation marker missing");
    Marker m;
    std::string root, extra;
    std::istringstream in(raw);
    if (!(in >> std::quoted(root) >> m.id >> m.nonce >> m.device >> m.inode)
        || (in >> extra) || !m.id || !safe_label(m.nonce) || !fs::path(root).is_absolute())
        throw std::runtime_error("invalid reservation marker");
    m.root = root;
    return m;
}

std::string marker(const Store& store, const Record& r, const struct stat& inode)
{
    std::ostringstream out;
    out << std::quoted(store.root.string()) << ' ' << r.id << ' ' << r.nonce << ' '
        << inode.st_dev << ' ' << inode.st_ino;
    return out.str();
}

std::string sample_text(const Kernel& k)
{
    std::ostringstream out;
    out << "pressure=" << k.pressure << " swapouts=" << k.swapouts << " load1=" << k.load;
    return out.str();
}

std::string peers(Store& store, Id self)
{
    bool good = true;
    auto records = live(store, good);
    return totals_text(store.config, records, self) + (good ? "" : " corrupt-peer-state");
}

void uncertain(Store& store, Record& r, bool known, std::string reason)
{
    const auto lease = store.lock();
    r = store.read("live", r.id);
    if (r.state == State::released) return;
    r.state = known ? State::accounted : State::uncertain;
    r.gate = Gate::closed;
    r.note = std::move(reason);
    advance(store, r, "ORPHAN", r.note);
}

void close_gate(Store& store, Record& r, std::string_view type, std::string_view note)
{
    const auto lease = store.lock();
    r = store.read("live", r.id);
    r.gate = Gate::closed;
    r.note = note;
    advance(store, r, type, r.note);
}

int watch(Store& store, Record r, Fd shared, const struct stat& inode, pid_t child, Kernel initial, bool mpi)
{
    int status = 0;
    bool reaped = false, complete = true, stopped = false, signaled = false, guard_stop = false;
    const auto started = now();
    Tick stop_at = 0, over_cpu_at = 0, prior_tick = started;
    std::uint64_t peak = 0, peak_rss = 0, sampled_cpu = 0;
    std::optional<double> peak_cpu;
    bool sampled = false;
    bool footprint_reported = false, cpu_reported = false;
    std::map<pid_t, std::pair<Identity, std::uint64_t>> last;
    std::map<pid_t, Identity> roster, term_sent;
    const auto token_path = store.root / key("live", r.id) / "token";
    const auto launcher = r.launcher;
    bool waited_for_token = false, waited_for_session = false, waited_for_roster = false;
    unsigned incomplete_probes = 0;
    if (r.launcher.pid > 1) roster.emplace(r.launcher.pid, r.launcher);
    std::string reason = "normal";
    fault("before-scan", store.root);
    for (;;) {
        if (!reaped) {
            const auto result = waitpid(child, &status, WNOHANG);
            if (result == child) {
                reaped = true;
                // Close authorization before examining the final roster. Any
                // preexisting SH attachment can still block the EX probe.
                close_gate(store, r, "DRAIN", "launcher reaped");
                signaled = !WIFEXITED(status);
            } else if (result < 0 && errno != EINTR) {
                uncertain(store, r, true, "launcher reap unavailable");
                return 1;
            }
        }
        const auto scan = discover(launcher, inode, roster);
        complete = scan.complete;
        mpi |= scan.mpi;
        for (const auto& p : scan.owned) roster[p.pid] = p;
        std::vector<Identity> changes, active;
        std::uint64_t footprint = 0, rss = 0, cpu = 0;
        bool saw_delta = false;
        for (const auto& [pid, p] : roster) {
            changes.push_back(p);
            const auto live = presence(p);
            if (live == Presence::unknown) complete = false;
            if (live != Presence::alive) continue;
            active.push_back(p);
            if (const auto metrics = usage(p)) {
                sampled = true;
                footprint += metrics->footprint;
                rss += metrics->rss;
                auto& old = last[pid];
                if (old.first == p && metrics->cpu_ns >= old.second) {
                    saw_delta = true;
                    cpu += metrics->cpu_ns - old.second;
                    sampled_cpu += metrics->cpu_ns - old.second;
                } else if (old.first != p) {
                    sampled_cpu += metrics->cpu_ns;
                }
                old = {p, metrics->cpu_ns};
            }
        }
        if (changes != r.roster) {
            const auto lease = store.lock();
            r = store.read("live", r.id);
            r.roster = std::move(changes);
            advance(store, r);
        }
        peak = std::max(peak, footprint);
        peak_rss = std::max(peak_rss, rss);
        const auto k = kernel();
        const auto t = now();
        if (saw_delta && t > prior_tick)
            peak_cpu = std::max(peak_cpu.value_or(0), static_cast<double>(cpu) / (t - prior_tick));
        const bool many_cpu = t > prior_tick && static_cast<long double>(cpu) / (t - prior_tick) > r.request.cpu + 1;
        over_cpu_at = many_cpu ? (over_cpu_at ? over_cpu_at : t) : 0;
        prior_tick = t;
        const bool memory_violation = !footprint_reported && peak > r.request.bytes + r.request.bytes / 4;
        const bool cpu_violation = !cpu_reported && over_cpu_at && t - over_cpu_at >= 30 * second;
        if (memory_violation || cpu_violation) {
            const auto lease = store.lock();
            r = store.read("live", r.id);
            advance(store, r, "VIOLATION", memory_violation ? "footprint above declaration by 25%" : "cpu above declaration for 30s");
            footprint_reported |= memory_violation;
            cpu_reported |= cpu_violation;
        }

        if (!stopped) {
            if (interrupted()) reason = "signal";
            else if (footprint > footprint_cap) reason = "footprint-cap";
            else if (k.swapouts != initial.swapouts) reason = "swapouts";
            else if (k.pressure != 1) reason = "pressure";
            else if (r.deadline && t >= r.deadline) reason = "limit";
            else if (signaled && !active.empty()) reason = "launcher-failed";
            if (reason != "normal") {
                stopped = true;
                guard_stop = !signaled;
                stop_at = t;
                close_gate(store, r, "STOP", reason + " " + sample_text(k));
            }
        }
        if (stopped) {
            // Signal only identities established by the live job, its
            // ancestry, or its token. A saved session/PGID alone is a fence.
            for (const auto& p : active) {
                if (t - stop_at >= 5 * second) deliver(p, SIGKILL);
                else if (const auto it = term_sent.find(p.pid); it == term_sent.end() || it->second != p) {
                    if (deliver(p, SIGTERM)) term_sent[p.pid] = p;
                }
            }
        }
        if (reaped) {
            waited_for_session |= scan.session_live;
            waited_for_roster |= !active.empty();
        }
        if (reaped) {
            const bool certified = r.coverage == Coverage::local || r.coverage == Coverage::leaf;
            const bool allow_closure = certified
                ? !signaled || r.coverage == Coverage::leaf
                : r.coverage == Coverage::unknown && !mpi && (!signaled || guard_stop);
            Fd exclusive;
            if (complete && allow_closure) {
                shared.close();
                exclusive = token(token_path, LOCK_EX);
                if (!exclusive) waited_for_token = true;
                else if (!active.empty() || scan.session_live) exclusive.close();
                else {
                    const auto final = discover(launcher, inode, roster);
                    complete &= final.complete && token_inode(exclusive.value, inode);
                    mpi |= final.mpi;
                    if (final.session_live || !final.owned.empty()) {
                        waited_for_session |= final.session_live;
                        waited_for_roster |= !final.owned.empty();
                        for (const auto& p : final.owned) roster[p.pid] = p;
                        exclusive.close();
                    }
                }
            }
            // A process can be between BSD publication and session lookup.
            // Retry that observation while the reservation stays charged.
            incomplete_probes = complete ? 0 : incomplete_probes + 1;
            if (active.empty() && (!scan.session_live || !complete)
                && ((exclusive && complete) || incomplete_probes >= 6 || !allow_closure)) {
                const int result = WIFEXITED(status) && (!stopped || WEXITSTATUS(status) != 0) ? WEXITSTATUS(status) : 1;
                const auto lease = store.lock();
                r = store.read("live", r.id);
                const auto elapsed = t - started;
                std::optional<double> mean_cpu;
                if (sampled && elapsed > 0) mean_cpu = static_cast<double>(sampled_cpu) / elapsed;
                const bool overdeclared = result == 0 && !stopped && complete && elapsed >= second
                    && peak_cpu && mean_cpu && r.request.cpu - std::max(*peak_cpu, *mean_cpu) >= 0.5;
                const auto proof = reason + " status=" + std::to_string(status) + " peak_bytes=" + std::to_string(peak)
                    + " peak_rss_bytes=" + std::to_string(peak_rss)
                    + " sampled_cpu_ns=" + std::to_string(sampled_cpu)
                    + " declared_cpu=" + std::to_string(r.request.cpu)
                    + " mean_cpu=" + cpu_cores(mean_cpu) + " peak_cpu=" + cpu_cores(peak_cpu)
                    + (overdeclared ? " over-declared-cpu" : "")
                    + " visibility=" + std::to_string(complete)
                    + " waited_token=" + std::to_string(waited_for_token)
                    + " waited_session=" + std::to_string(waited_for_session)
                    + " waited_roster=" + std::to_string(waited_for_roster)
                    + " " + sample_text(k) + " " + peers(store, r.id);
                advance(store, r, "FINISH", proof);
                if (complete && (certified || !mpi) && r.gate == Gate::closed
                    && retire(store, r, exclusive, certified ? "certified local closure; " + proof
                                                             : "observed local closure; " + proof))
                    return result;
                r.state = State::uncertain;
                r.note = (!r.children.empty() ? "unclosed nested reservations; "
                           : mpi && !certified ? "MPI launch requires an ownership declaration; "
                                               : "incomplete launch or termination proof; ") + proof;
                advance(store, r, "ORPHAN", r.note);
                return result;
            }
        }
        if (stopped && t - stop_at >= store.config.teardown) {
            uncertain(store, r, !active.empty() || scan.session_live || waited_for_token, "teardown grace exhausted");
            return WIFEXITED(status) && reaped && WEXITSTATUS(status) != 0 ? WEXITSTATUS(status) : 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(330));
    }
}

int supervise(Store& store, Record r, Fd shared, Pipe& gate, Pipe& ready, const std::string& disk, char* const argv[])
{
    gate.write.close();
    ready.read.close();
    r.guard = identity(getpid());
    if (!r.guard.pid) return 1;
    struct stat inode{};
    if (fstat(shared.value, &inode)) return 1;
    {
        const auto lease = store.lock();
        auto current = store.read("live", r.id);
        struct stat path{};
        const auto token_path = store.root / key("live", r.id) / "token";
        if (current.gate != Gate::sealed || current.state != State::prelaunch
            || current.nonce != r.nonce || lstat(token_path.c_str(), &path)
            || !token_inode(shared.value, path)) return 1;
        current.guard = r.guard;
        advance(store, current, "GUARD", "startup token verified");
    }
    fault("guard-ready", store.root);
    if (!send(ready.write, 'R') || !receive(gate.read, 'G')) return 1;
    fault("guard-go", store.root);
    const auto initial = kernel();
    if (initial.pressure != 1 || initial.swapouts == std::numeric_limits<std::uint64_t>::max()) {
        uncertain(store, r, false, "kernel preflight failed after authorization");
        return 1;
    }
    std::ostringstream memory;
    memory << std::fixed << std::setprecision(16) << static_cast<double>(r.request.bytes) / gib;
    const auto deadline_epoch = std::chrono::ceil<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch() + std::chrono::nanoseconds(r.deadline - now()));
    const std::array<std::pair<const char*, std::string>, 9> environment{{
        {marker_key.data(), marker(store, r, inode)},
        {"LSCHED_DEPLOYMENT_ROOT", store.root.string()},
        {"LSCHED_LANE", r.lane},
        {"LSCHED_LABEL", r.label},
        {"LSCHED_CLASS", std::string(name(r.request.kind))},
        {"LSCHED_EXCLUSIVE", is_exclusive(r.request) ? "1" : "0"},
        {"LSCHED_CPU", std::to_string(r.request.cpu)},
        {"LSCHED_MEM_GIB", memory.str()},
        {"LSCHED_DEADLINE_EPOCH", r.deadline ? std::to_string(deadline_epoch.count()) : ""}
    }};
    Pipe exec_gate, session_ready;
    fault("before-fork", store.root);
    const auto child = fork();
    if (child < 0) return 1;
    if (!child) {
        exec_gate.write.close();
        session_ready.read.close();
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        if (setsid() < 0 || !send(session_ready.write, 'S') || !receive(exec_gate.read, 'X')) _exit(125);
        fault("before-exec", store.root);
        // The nested guard keeps the parent pin. Its launcher inherits the
        // nested token in the standard slot and the pin closes on exec.
        if (r.parent && shared.value != token_fd) close(token_fd);
        if (!install_token(shared, inode) || setenv("LSCHED_DISK_GIB", disk.c_str(), 1)) _exit(125);
        for (const auto& [key, value] : environment)
            if (setenv(key, value.c_str(), 1)) _exit(125);
        execvp(argv[0], argv);
        _exit(errno == ENOENT ? 127 : 126);
    }
    exec_gate.read.close();
    session_ready.write.close();
    const bool session = receive(session_ready.read, 'S');
    fault("forked", store.root);
    const auto launcher = identity(child);
    bool allowed = false;
    {
        const auto lease = store.lock();
        r = store.read("live", r.id);
        allowed = session && launcher.pid && r.state == State::prelaunch && r.gate == Gate::authorized
            && (!r.deadline || r.deadline > now()) && !interrupted();
        if (allowed) {
            r.state = State::running;
            r.launcher = launcher;
            r.note = "launcher acknowledged behind exec gate";
            auto start = sample_text(initial) + " " + peers(store, r.id);
            if (r.request.kind == Class::baseline && initial.load > 3) start += " baseline-loaded";
            advance(store, r, "START", start);
        }
    }
    fault("running", store.root);
    if (!allowed || !send(exec_gate.write, 'X')) {
        exec_gate.write.close();
        waitpid(child, nullptr, 0);
        uncertain(store, r, false, "exec handoff failed");
        return 1;
    }
    bool mpi = false;
    for (auto a = argv; *a; ++a) mpi |= mpi_launcher(*a);
    return watch(store, r, std::move(shared), inode, child, initial, mpi);
}
}

bool interrupted() { return stop_signal != 0; }
void install_handlers()
{
    struct sigaction action{};
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    for (int sig : {SIGINT, SIGTERM, SIGHUP}) sigaction(sig, &action, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

Coverage coverage(const Store& store, char* const argv[], bool strict)
{
    // These system leaf commands have no alternate payload or launcher mode.
    if (leaf(argv[0])) return Coverage::leaf;
    try {
        std::istringstream lines(read_file(store.root / "ownership.txt"));
        for (std::string line; std::getline(lines, line);) {
            if (line.empty() || line[0] == '#') continue;
            if (line == "strict") { strict = true; continue; }
            std::istringstream fields(line);
            std::string argument;
            if (!(fields >> std::quoted(argument))) continue;
            const bool prefix = argument == "prefix";
            if (prefix && !(fields >> std::quoted(argument))) continue;
            if (argument != argv[0] || !fs::path(argument).is_absolute()) continue;
            for (std::size_t i = 1;; ++i) {
                fields >> std::ws;
                if (fields.eof()) {
                    const bool has_suffix = argv[i] != nullptr;
                    if (prefix == has_suffix) return Coverage::local;
                    break;
                }
                if (!argv[i] || !(fields >> std::quoted(argument)) || argument != argv[i]) break;
            }
        }
    } catch (const std::system_error& e) {
        if (e.code().value() != ENOENT) throw;
    }
    return strict ? Coverage::strict : Coverage::unknown;
}

int launch(Store& store, Record r, Fd shared, const std::string& disk, char* const argv[])
{
    Pipe gate, ready;
    const auto guard = fork();
    if (guard < 0) return 1;
    if (!guard) {
        if (setpgid(0, 0) < 0) _exit(1);
        try { _exit(supervise(store, r, std::move(shared), gate, ready, disk, argv)); }
        catch (const std::exception& e) {
            dprintf(STDERR_FILENO, "lsched guard: %s\n", e.what());
            _exit(1);
        }
    }
    gate.read.close();
    ready.write.close();
    const bool ack = receive(ready.read, 'R');
    const auto verified = identity(guard);
    bool authorized = false;
    try {
        if (ack && verified.pid && !interrupted()) {
            const auto lease = store.lock();
            r = store.read("live", r.id);
            if (r.guard == verified && r.state == State::prelaunch && r.gate == Gate::sealed) {
                r.gate = Gate::authorized;
                r.note = "start authorized";
                advance(store, r, "AUTHORIZE", r.note);
                authorized = true;
            }
        }
        fault("authorized", store.root);
        shared.close();
        if (authorized) send(gate.write, 'G');
    } catch (const std::exception& e) {
        std::cerr << "lsched: " << e.what() << '\n';
    }
    gate.write.close();
    int result = 0;
    for (;;) {
        const auto waited = waitpid(guard, &result, WNOHANG);
        if (waited == guard) break;
        if (waited < 0 && errno != EINTR) return 1;
        if (interrupted()) deliver(verified, stop_signal);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return WIFEXITED(result) ? WEXITSTATUS(result) : 128 + WTERMSIG(result);
}

namespace {
Fd attachment(const Marker& m, struct stat& wanted)
{
    const auto dir = m.root / key("live", m.id);
    const auto path = dir / "token";
    fault("attach-before-open", m.root);
    Fd fd(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (!fd) throw std::runtime_error("reservation token unavailable");
    fault("attach-before-lock", m.root);
    struct stat actual{};
    wanted.st_dev = m.device;
    wanted.st_ino = m.inode;
    if (flock(fd.value, LOCK_SH | LOCK_NB) || !token_inode(fd.value, wanted)
        || lstat(path.c_str(), &actual) || actual.st_dev != wanted.st_dev || actual.st_ino != wanted.st_ino)
        throw std::runtime_error("reservation retired or token mismatch");
    return fd;
}

bool authorized(const Record& r, std::string_view boot)
{
    return r.boot == boot && r.state == State::running && r.gate == Gate::authorized
        && presence(r.guard) == Presence::alive && (!r.deadline || now() < r.deadline);
}
}

int attach(char* const argv[])
{
    const auto m = marker();
    struct stat wanted{};
    auto fd = attachment(m, wanted);
    const auto r = parse_record(read_file(m.root / key("live", m.id) / "record"));
    if (r.id != m.id || r.nonce != m.nonce || !authorized(r, boot_id()))
        throw std::runtime_error("reservation is outside its authorized launch phase");
    fault("attach-before-exec", m.root);
    if (!install_token(fd, wanted)) throw std::runtime_error("cannot inherit reservation token");
    execvp(argv[0], argv);
    return errno == ENOENT ? 127 : 126;
}

int run_nested(Record child, const std::string& disk, char* const argv[], bool strict)
{
    const auto m = marker();
    struct stat wanted{};
    auto pin = attachment(m, wanted);
    if (fcntl(token_fd, F_GETFD) >= 0 && !token_inode(token_fd, wanted))
        throw std::runtime_error("occupied reservation token descriptor");
    Store store(m.root);
    child.front = identity(getpid());
    if (!child.front.pid) throw std::runtime_error("nested submitter identity unavailable");
    child.coverage = coverage(store, argv, strict);
    Fd shared;
    {
        const auto lease = store.lock();
        auto parent = store.read("live", m.id);
        if (parent.nonce != m.nonce || !authorized(parent, store.boot))
            throw std::runtime_error("reservation is outside its authorized launch phase");
        bool strict_ancestor = parent.coverage == Coverage::strict;
        for (auto ancestor = parent; ancestor.parent;) {
            const auto id = ancestor.id;
            ancestor = store.read("live", ancestor.parent);
            if (!authorized(ancestor, store.boot) || !std::ranges::binary_search(ancestor.children, id))
                throw std::runtime_error("ancestor reservation is outside its authorized launch phase");
            strict_ancestor |= ancestor.coverage == Coverage::strict;
        }
        if (strict_ancestor && child.coverage == Coverage::unknown) child.coverage = Coverage::strict;
        if ((child.request.kind != Class::job && child.request.kind != parent.request.kind)
            || (child.request.exclusive && !is_exclusive(parent.request))
            || (child.request.limit && (!parent.deadline || child.request.limit < parent.deadline - now())))
            throw std::runtime_error("nested request requires a separate reservation");
        child.request.kind = parent.request.kind;
        child.request.limit = parent.request.limit;
        if (!valid(store.config, child.request)) throw std::runtime_error("invalid nested declaration");
        std::vector<Reservation> siblings;
        const auto members = parent.children;
        for (const auto id : members) {
            auto sibling = store.read("live", id);
            if (sibling.parent != parent.id || sibling.boot != parent.boot)
                throw std::runtime_error("inconsistent nested membership");
            if (sibling.state == State::released) {
                auto ex = token(store.root / key("live", id) / "token", LOCK_EX);
                if (!retire(store, sibling, ex, sibling.note))
                    throw std::runtime_error("nested-closure-pending");
                parent = store.read("live", parent.id);
            } else {
                siblings.push_back({id, sibling.request, sibling.state, {}});
            }
        }
        const auto fit = nested_fit(parent.request, siblings, child.request);
        if (fit == Reason::cpu) throw std::runtime_error("nested-envelope-cpu");
        if (fit == Reason::memory) throw std::runtime_error("nested-envelope-memory");

        child.id = store.allocate();
        child.parent = parent.id;
        child.state = State::prelaunch;
        child.deadline = parent.deadline;
        child.created = child.heartbeat = now();
        child.boot = store.boot;
        child.nonce = unique_nonce();
        child.uid = geteuid();
        child.note = "nested start gate sealed";
        shared = store.stage(child.id, child, LOCK_SH);
        parent.children.push_back(child.id);
        ++parent.revision;
        store.commit({update("live", parent), relocate("stage", "live", child.id),
                      event(child, "NESTED", child.note)});
    }
    std::cerr << "lsched: nested under " << m.id << " id=" << child.id << '\n';
    return launch(store, std::move(child), std::move(shared), disk, argv);
}

bool cancel(Store& store, Id id)
{
    Record r;
    {
        const auto lease = store.lock();
        if (cancel_waiting(store, id)) return true;
        r = store.read("live", id);
        if (r.uid != geteuid() || r.boot != store.boot || !r.guard.pid
            || (r.state != State::running && r.state != State::prelaunch)) return false;
    }
    return deliver(r.guard, SIGTERM);
}
bool reconcile(Store& store, Id id, std::string_view proof)
{
    auto check = [&] {
        const auto lease = store.lock();
        return store.read("live", id);
    };
    auto r = check();
    if (r.boot == store.boot && (presence(r.guard) != Presence::gone
        || presence(r.front) != Presence::gone || presence(r.launcher) != Presence::gone
        || std::ranges::any_of(r.roster, [](Identity p) { return presence(p) != Presence::gone; }))) return false;
    auto exclusive = token(store.root / key("live", id) / "token", LOCK_EX);
    if (!exclusive) return false;
    if (r.boot == store.boot && r.launcher.pid) {
        struct stat inode{};
        if (fstat(exclusive.value, &inode)) return false;
        std::map<pid_t, Identity> roster;
        for (const auto& p : r.roster) roster.emplace(p.pid, p);
        for (int attempt = 0; ; ++attempt) {
            const auto scan = discover(r.launcher, inode, roster);
            if (scan.session_live || !scan.owned.empty()) return false;
            if (scan.complete) break;
            if (attempt == 2) return false;
            // Process-table and session observations can disagree transiently.
            // Keep the token exclusive and require a fresh complete scan.
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    const auto lease = store.lock();
    const auto current = store.read("live", id);
    if (current.revision != r.revision || current.nonce != r.nonce) return false;
    return retire(store, r, exclusive, "operator attestation uid=" + std::to_string(geteuid()) + " " + std::string(proof));
}
}
