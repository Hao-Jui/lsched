#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <libproc.h>
#include <mach/mach.h>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/proc.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {
using Args = std::vector<std::string>;
using Env = std::map<std::string, std::string>;
struct Proc {
    pid_t pid;
    std::uint64_t sec, usec;
};
std::string binary, self;

void expect(bool ok, const std::string& text)
{
    if (!ok) throw std::runtime_error(text);
}
std::string read(const fs::path& path)
{
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file), {}};
}
void write(const fs::path& path, std::string_view text)
{
    std::ofstream out(path);
    out << text;
    out.close();
    expect(static_cast<bool>(out) && chmod(path.c_str(), 0600) == 0, "write fixture " + path.string());
}
bool contains(std::string_view text, std::string_view match) { return text.find(match) != text.npos; }
std::size_t occurrences(std::string_view text, std::string_view match)
{
    std::size_t count = 0;
    for (auto where = text.find(match); where != text.npos; where = text.find(match, where + match.size())) ++count;
    return count;
}
template<class Ready> void until(Ready ready, std::string_view message, int seconds = 20)
{
    const auto expiry = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    do {
        if (ready()) return;
        std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < expiry);
    throw std::runtime_error("timeout " + std::string(message));
}

Proc process(pid_t pid)
{
    proc_bsdinfo b{};
    if (pid < 2 || proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &b, sizeof b) != sizeof b || b.pbi_uid != geteuid()
        || b.pbi_status == SZOMB)
        return {0, 0, 0};
    return {pid, b.pbi_start_tvsec, b.pbi_start_tvusec};
}
bool same(Proc p)
{
    const auto current = process(p.pid);
    return current.pid && current.sec == p.sec && current.usec == p.usec;
}
bool signal_to(Proc p, int signal)
{
    if (!same(p)) return false;
    mach_port_t port = MACH_PORT_NULL;
    if (task_name_for_pid(mach_task_self(), p.pid, &port) != KERN_SUCCESS) return false;
    audit_token_t token{};
    mach_msg_type_number_t size = TASK_AUDIT_TOKEN_COUNT;
    const auto rc = task_info(port, TASK_AUDIT_TOKEN, reinterpret_cast<task_info_t>(&token), &size);
    mach_port_deallocate(mach_task_self(), port);
    return !rc && token.val[5] == static_cast<unsigned>(p.pid) && same(p)
        && proc_signal_with_audittoken(&token, signal) == 0;
}

struct Fixture {
    fs::path root;
    unsigned counter = 0;
    struct Child { Proc process; fs::path log; int status = -1; };
    std::vector<Child> children;
    std::vector<Proc> known;
    Fixture()
    {
        std::string pattern = (fs::temp_directory_path() / "lsched-test.XXXXXXXX").string();
        const char* dir = mkdtemp(pattern.data());
        expect(dir != nullptr, "mkdtemp");
        root = dir;
        fs::create_symlink(self, root / "machine-disk-gate");
    }
    ~Fixture()
    {
        for (auto& child : children) {
            if (child.status < 0 && waitpid(child.process.pid, nullptr, WNOHANG) == 0) {
                signal_to(child.process, SIGKILL);
                while (waitpid(child.process.pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
        }
        for (auto p : known) signal_to(p, SIGKILL);
        std::error_code err;
        fs::remove_all(root, err);
    }
    std::size_t start(Args args, const Env& env = {}, const std::string& program = binary)
    {
        const auto output = root / ("log-" + std::to_string(counter++));
        const auto pid = fork();
        expect(pid >= 0, "fixture fork");
        if (!pid) {
            if (env.contains("LSCHED_FIXTURE_GROUP") && setpgid(0, 0)) _exit(126);
            const auto fd = open(output.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0600);
            if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) _exit(126);
            close(fd);
            if (getenv("LSCHED_RESERVATION")) close(71);
            unsetenv("LSCHED_RESERVATION");
            setenv("LSCHED_ROOT", root.c_str(), 1);
            const auto path = root.string() + ":/opt/homebrew/bin:/usr/bin:/bin";
            setenv("PATH", path.c_str(), 1);
            for (const auto& [k, v] : env) setenv(k.c_str(), v.c_str(), 1);
            if (env.contains("LSCHED_FIXTURE_CWD") && chdir(root.c_str())) _exit(126);
            args.insert(args.begin(), program);
            std::vector<char*> argv;
            for (auto& s : args) argv.push_back(s.data());
            argv.push_back(nullptr);
            execv(program.c_str(), argv.data());
            _exit(127);
        }
        auto p = process(pid);
        if (!p.pid) p.pid = pid;
        children.push_back({p, output});
        return children.size() - 1;
    }
    std::pair<int,std::string> wait(std::size_t child)
    {
        auto& c = children.at(child);
        until([&] {
            if (c.status >= 0) return true;
            int status = 0;
            if (waitpid(c.process.pid, &status, WNOHANG) != c.process.pid) return false;
            c.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            return true;
        }, "child " + std::to_string(c.process.pid) + " log=" + read(c.log), 40);
        return {c.status, read(c.log)};
    }
    std::pair<int,std::string> cmd(Args args, const Env& env = {}) { return wait(start(std::move(args), env)); }
    std::string output(Args args, const Env& env = {})
    {
        auto [rc, text] = cmd(std::move(args), env);
        expect(rc == 0, "unexpected command failure " + text);
        return text;
    }
    Proc hit(const std::string& point)
    {
        pid_t pid = 0;
        until([&] { std::istringstream in(read(root / ("hit-" + point))); return bool(in >> pid); }, point);
        const auto p = process(pid);
        expect(p.pid, "missing fault subject " + point);
        known.push_back(p);
        return p;
    }
    void resume(const std::string& point) { write(root / ("go-" + point), "go"); }
    Proc from_queue(std::uint64_t id, const std::string& field)
    {
        Proc p{};
        until([&] {
            std::istringstream in(output({"queue", "--raw"}));
            for (std::string line; std::getline(in, line);) {
                if (!line.starts_with(std::to_string(id) + " ")) continue;
                const auto at = line.find(field + '=');
                if (at != line.npos) {
                    p = process(std::atoi(line.c_str() + at + field.size() + 1));
                    if (p.pid) return true;
                }
            }
            return false;
        }, "queue " + field);
        known.push_back(p);
        return p;
    }
    void certify(const Args& args)
    {
        std::ostringstream out;
        for (const auto& a : args) out << std::quoted(a) << ' ';
        write(root / "ownership.txt", out.str() + "\n");
    }
};

Args sleep_job(std::string duration, std::string name = "sleep", Args args = {})
{
    args.insert(args.begin(), {"run", "--mem", "128MiB", "-J", name, "--disk", "0"});
    args.insert(args.end(), {"--", "/bin/sleep", duration});
    return args;
}

int actor(int argc, char** argv)
{
    const auto mode = std::string_view(argv[1]);
    if (mode == "peer-loop") {
        for (int index = 0; index < 3; ++index) {
            const auto label = "short-" + std::to_string(index);
            const auto child = fork();
            if (child < 0) return 2;
            if (!child) {
                execl(argv[2], argv[2], "run", "--lane", argv[3], "-J", label.c_str(), "-p", "timing",
                      "-t", index == 0 ? "1m" : "5m", "--mem", "128MiB", "--disk", "0",
                      "--", "/bin/sleep", ".08", static_cast<char*>(nullptr));
                _exit(127);
            }
            int status = 0;
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            if (!WIFEXITED(status) || WEXITSTATUS(status)) return 1;
        }
        return 0;
    }
    if (mode == "background-mpi") {
        const auto child = fork();
        if (child < 0) return 2;
        if (!child) {
            close(71);
            execv(argv[2], argv + 2);
            _exit(127);
        }
        write("mpi-child", std::to_string(child));
        until([] { return access("release-launcher", F_OK) == 0; }, "release raw MPI launcher", 8);
        return 0;
    }
    if (mode == "launch-mpi") {
        const char* dylib = getenv("LSCHED_FIXTURE_INTERPOSER");
        if (dylib && setenv("DYLD_INSERT_LIBRARIES", dylib, 1)) return 2;
        execv(argv[2], argv + 2);
        return 127;
    }
    if (mode == "ordered") {
        const auto base = fs::path(getenv("LSCHED_ROOT"));
        for (const auto* lock : {"fixture-build", "fixture-suite"}) {
            const auto fd = open((base / lock).c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
            if (fd < 0 || flock(fd, LOCK_EX)) return 2;
        }
        const auto child = fork();
        if (child < 0) return 2;
        if (!child) {
            execl(argv[2], argv[2], "run", "--", "/bin/sleep", ".05", static_cast<char*>(nullptr));
            _exit(127);
        }
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }
    if (mode == "legacy") {
        const auto root = fs::path(argv[2]);
        if (!fs::exists(root / "legacy-enabled")) return 75;
        std::ofstream out(root / "legacy-data", std::ios::app);
        out << "legacy fixture row\n";
        return out ? 0 : 1;
    }
    if (mode == "fd-report") {
        std::ostringstream out;
        out << "pid=" << getpid() << " pgid=" << getpgrp() << " sid=" << getsid(0)
            << " fd71=" << fcntl(71, F_GETFD) << '\n';
        write(argv[2], out.str());
        std::this_thread::sleep_for(1s);
        return 0;
    }
    if (mode == "emit") { write(argv[2], "entered"); return 0; }
    if (mode == "burn-cpu") {
        const auto child = fork();
        if (child < 0) return 3;
        if (!child) {
            const std::string done = std::string(argv[2]) + ".go";
            write(argv[2], std::to_string(getpid()));
            const auto end = std::chrono::steady_clock::now() + 20s;
            while (access(done.c_str(), F_OK) != 0) {
                const auto check = std::chrono::steady_clock::now() + 10ms;
                if (check >= end) _exit(3);
                while (std::chrono::steady_clock::now() < check) {}
            }
            _exit(0);
        }
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        return status == 0 ? 0 : 3;
    }
    if (mode == "lock-fd") {
        const auto path = fs::path(getenv("LSCHED_ROOT")) / "lock";
        struct stat expected{};
        if (stat(path.c_str(), &expected)) return 2;
        for (int fd = 3; fd < 256; ++fd) {
            struct stat actual{};
            if (!fstat(fd, &actual) && actual.st_ino == expected.st_ino && actual.st_dev == expected.st_dev)
                return 3;
        }
        return 0;
    }
    if (mode != "helper" || argc != 4) return 2;
    const std::string kind = argv[3];
    if (kind == "marker") {
        const char* marker = getenv("LSCHED_RESERVATION");
        if (!marker) return 3;
        write(argv[2], marker);
        std::this_thread::sleep_for(8s);
        return 0;
    }
    const auto child = fork();
    if (child < 0) return 3;
    if (!child) {
        if (kind != "group-keep" && kind != "group-drop") {
            if (setsid() < 0) _exit(3);
            const auto detached = fork();
            if (detached) _exit(detached < 0 ? 3 : 0);
        }
        if (kind == "group-drop" || kind == "drop") close(71);
        if (kind == "ignore") signal(SIGTERM, SIG_IGN);
        write(argv[2], std::to_string(getpid()));
        std::this_thread::sleep_for(kind == "ignore" ? 10s : 1900ms);
        _exit(0);
    }
    int status = 0;
    if (kind != "group-keep" && kind != "group-drop")
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (kind != "ignore") {
        const auto go = std::string(argv[2]) + ".go";
        for (int i = 0; i < 400 && access(go.c_str(), F_OK) != 0; ++i)
            std::this_thread::sleep_for(10ms);
    }
    return status;
}

void caps()
{
    Fixture f;
    const auto resident = f.start(sleep_job("4", "unresolved", {"--mem", "6GiB"}));
    const auto guard = f.from_queue(1, "guard");
    const auto launcher = f.from_queue(1, "launcher");
    const auto state = f.root / "live/1/record";
    const auto original = read(state);
    write(state, "malformed");
    expect(signal_to(guard, SIGKILL), "race supervisor loss");
    f.wait(resident);
    std::vector<std::size_t> jobs;
    for (int i = 0; i < 50; ++i)
        jobs.push_back(f.start(sleep_job("0.1", "race-" + std::to_string(i))));
    until([&] { return contains(read(f.children[jobs.front()].log), "corrupt-state"); },
          "race behind corrupt live owner");
    write(state, original);
    for (const auto job : jobs) {
        const auto [rc, text] = f.wait(job);
        expect(rc == 0 && contains(text, "ADMIT"), "race admission " + text);
    }
    const auto history = f.output({"history"});
    if (occurrences(history, "\tADMIT\t") != 51 || occurrences(history, "\tEND\t") != 50)
        throw std::runtime_error("lost admission or release\n" + f.output({"queue", "--raw"}));
    for (std::istringstream lines(history); lines;) {
        std::string line;
        std::getline(lines, line);
        if (!contains(line, "\tADMIT\t")) continue;
        const auto n = line.find("booked_cpu=");
        expect(n != line.npos && std::atoi(line.c_str() + n + 11) < 12, "CPU overcommit");
        const auto memory = line.find("booked_GiB=");
        expect(memory != line.npos && std::atof(line.c_str() + memory + 11) <= 16.0 - .125,
               "memory overcommit");
    }
    expect(contains(f.output({"queue", "--raw"}), "booked_cpu=1 booked_GiB=6"), "unresolved charge was lost");
    {
        const auto view = f.output({"queue"});
        expect(contains(view, "ID  STATE") && contains(view, "ORPHAN-") && contains(view, "Reserved: 1 of ")
                   && contains(view, " 6.0 of "), "readable queue lost the orphan or its charge");
    }
    until([&] { return !same(launcher); }, "race orphan completed locally");
    f.output({"reconcile", "1", "--proof", "fixture independently tracked the only launcher through exit"});
    expect(contains(f.output({"queue", "--raw"}), "booked_cpu=0"), "leaked normal charge");
    expect(contains(f.output({"queue"}), "No live jobs.\n\nReserved: 0 of "), "readable queue after release");
    std::cout << "I1/I5 50 admissions through guard loss and corruption; caps and event counts\n";
}

void classes()
{
    Fixture f;
    auto timing1 = f.start(sleep_job("1.3", "timing-one", {"-p", "timing", "-t", "4s"}));
    f.from_queue(1, "launcher");
    auto timing2 = f.start(sleep_job(".1", "timing-two", {"-p", "timing", "-t", "4s"}));
    until([&] { return contains(read(f.children[timing2].log), "exclusive"); }, "timing isolation");
    expect(f.wait(timing1).first == 0 && f.wait(timing2).first == 0, "timing execution");
    write(f.root / "priority.txt", "baseline local\n");
    auto baseline = f.start(sleep_job("3", "baseline", {"-p", "baseline", "-t", "2s"}));
    const auto guard = f.from_queue(3, "guard");
    const auto launch = f.from_queue(3, "launcher");
    expect(signal_to(guard, SIGKILL), "kill baseline supervisor");
    auto later = f.start(sleep_job(".1", "after-baseline"));
    until([&] { return contains(read(f.children[later].log), "exclusive"); }, "baseline exclusion");
    expect(f.wait(baseline).first != 0, "orphan baseline front status");
    until([&] { return !same(launch); }, "orphan baseline original sleep end");
    const auto q = f.output({"queue", "--raw"});
    expect(contains(q, "3 ORPHAN-UNCERTAIN baseline") && contains(q, "baseline=1"), "orphan baseline failed closed");
    f.output({"reconcile", "3", "--proof", "fixture launcher exited and all known startup actors terminated"});
    expect(f.wait(later).first == 0, "admission after baseline reconciliation");
    const auto history = f.output({"history"});
    const auto baseline_start = history.find("\tSTART\t3\t");
    expect(baseline_start != history.npos, "missing baseline start evidence");
    const auto start = history.substr(baseline_start, history.find('\n', baseline_start) - baseline_start);
    const auto load = start.find("load1=");
    expect(load != start.npos && contains(start, "baseline-loaded") == (std::atof(start.c_str() + load + 6) > 3),
           "baseline load marker");
    std::cout << "I2 concurrent timing and past-limit orphan baseline exclusion\n";
}

void drain_lost()
{
    Fixture f;
    write(f.root / "priority.txt", "baseline calibration\n");
    const auto bounded = f.start(sleep_job("9", "bounded", {"-t", "10s"}));
    const auto guard = f.from_queue(1, "guard");
    f.from_queue(1, "launcher");
    auto baseline = f.start(sleep_job(".1", "calibration",
                            {"-p", "baseline", "-t", "1m", "--lane", "calibration"}));
    until([&] { return contains(read(f.children[baseline].log), "drain"); }, "baseline drain armed");
    const auto ordinary = f.start(sleep_job(".1", "unlimited"));
    until([&] { return contains(read(f.children[ordinary].log), "drain"); }, "unlimited backfill held");
    expect(signal_to(guard, SIGSTOP), "lose limit enforcement");
    expect(f.wait(ordinary).first == 0, "lost enforcement kept drain armed");
    expect(signal_to(guard, SIGCONT), "resume supervisor");
    f.output({"cancel", "1"});
    expect(f.wait(bounded).first != 0 && f.wait(baseline).first == 0, "drain after enforcement restored");
    std::cout << "I8 finite drain arms, unlimited backfill waits and stopped supervision disarms it\n";
}

void helpers()
{
    {
        Fixture f;
        const auto result = f.cmd({"run", "--", "/bin/zsh", "-c", "echo hi; /bin/sleep 1"});
        expect(result.first == 0 && contains(result.second, "hi")
               && contains(f.output({"queue", "--raw"}), "booked_cpu=0"), "ordinary shell did not retire");
        std::cout << "closure shell children: END\n";
    }
    for (const std::string mode : {"group-keep", "group-drop", "keep", "drop", "flag", "policy"}) {
        Fixture f;
        const bool residual = mode == "drop" || mode == "flag" || mode == "policy";
        const auto actor_file = (f.root / "helper").string();
        Args args{"run", "--disk", "0"};
        if (mode == "policy") write(f.root / "ownership.txt", "strict\n");
        if (mode == "flag") args.push_back("--strict-closure");
        args.insert(args.end(), {"--", self, "helper", actor_file, residual ? "drop" : mode});
        const auto job = f.start(args, {{"LSCHED_TEST_POINT", "before-scan"}});
        f.hit("before-scan");
        const auto launcher = f.from_queue(1, "launcher");
        write(actor_file + ".go", "go");
        until([&] { return !read(actor_file).empty() && !same(launcher); }, "helper after launcher exit");
        const auto helper = process(std::atoi(read(actor_file).c_str()));
        expect(helper.pid, "helper identity");
        f.known.push_back(helper);
        f.resume("before-scan");
        if (!residual) {
            until([&] { return contains(f.output({"history"}), "launcher reaped"); }, "launcher reaped before helper");
            expect(same(helper) && contains(f.output({"queue", "--raw"}), "booked_cpu=1"), "live helper lost its charge");
        }
        expect(f.wait(job).first == 0, "helper launcher failed");
        const auto q = f.output({"queue", "--raw"});
        const auto history = f.output({"history"});
        if (mode == "flag" || mode == "policy") {
            expect(same(helper) && contains(q, "ORPHAN-UNCERTAIN"), "strict closure lost its charge");
            expect(f.cmd({"reconcile", "1", "--proof", ""}).first != 0, "missing required attestation");
        } else {
            expect(contains(q, "booked_cpu=0") && same(helper) == residual, "unexpected closure " + mode);
            expect(contains(history, mode == "group-drop" || residual ? "waited_token=0" : "waited_token=1"), "token proof " + mode);
            expect(contains(history, mode.starts_with("group-") ? "waited_session=1" : "waited_session=0"), "session proof " + mode);
        }
        std::cout << "I3/I4 closure " << mode << (residual && mode == "drop" ? " RESIDUAL: END while helper alive" :
                      residual ? ": charged after return" : ": END after helper exit") << '\n';
        until([&] { return !same(helper); }, "helper exit");
        if (mode == "flag" || mode == "policy")
            f.output({"reconcile", "1", "--proof", "fixture observed detached helper exit"});
    }
}

void attachment()
{
    for (const std::string point : {"attach-before-open", "attach-before-lock", "attach-before-exec"}) {
        Fixture f;
        const auto mark = (f.root / "marker").string();
        auto job = f.start({"run", "--disk", "0", "--", self, "helper", mark, "marker"});
        until([&] { return !read(mark).empty(); }, "launcher marker");
        auto attacher = f.start({"attach", "--", self, "emit", (f.root / "payload").string()},
                                {{"LSCHED_RESERVATION", read(mark)}, {"LSCHED_TEST_POINT", point}});
        f.hit(point);
        const auto launch = f.from_queue(1, "launcher");
        const auto guard = f.from_queue(1, "guard");
        expect(signal_to(guard, SIGKILL) && signal_to(launch, SIGKILL), "kill fixture owners");
        f.wait(job);
        until([&] { return !same(launch); }, "fixture launcher stopped");
        if (point == "attach-before-exec") {
            expect(f.cmd({"reconcile", "1", "--proof", "fixture attempted while attached"}).first != 0,
                   "retired through an attached token");
        } else {
            f.output({"reconcile", "1", "--proof", "launcher stopped; independent fixture attach is paused before SH"});
        }
        f.resume(point);
        const auto [rc, log] = f.wait(attacher);
        expect((rc == 0) == (point == "attach-before-exec"), "late attach result " + log);
        expect(fs::exists(f.root / "payload") == (point == "attach-before-exec"), "retired payload entered");
        if (point == "attach-before-exec")
            f.output({"reconcile", "1", "--proof", "attached fixture payload exited"});
    }
    std::cout << "I6 attach before open/lock and holding SH before payload exec\n";
}

void transitions()
{
    for (const std::string point : {"waiter-staged", "enqueued", "admission-staged", "admitted",
                                    "guard-ready", "authorized", "guard-go", "before-fork", "forked",
                                    "running", "before-exec", "terminal", "terminal-history"}) {
        Fixture f;
        auto j = f.start(sleep_job(".2", "transition"), {{"LSCHED_TEST_POINT", point}});
        const auto victim = f.hit(point);
        expect(signal_to(victim, SIGKILL), "kill at " + point);
        const auto result = f.wait(j);
        auto q = f.output({"queue", "--raw"});
        const auto h = f.output({"history"});
        const auto ends = occurrences(h, "\tEND\t");
        expect(ends <= 1, "duplicate terminal decision " + point);
        if (point == "terminal" || point == "terminal-history")
            expect(ends == 1 && contains(q, "booked_cpu=0"), "commit replay " + point + result.second);
        if (point == "authorized" || point == "guard-go" || point == "before-fork" || point == "forked" || point == "running")
            expect(contains(q, "booked_cpu=1"), "armed startup lost its charge " + point);
        if (point == "before-exec")
            expect(!contains(q, "WAITING"), "start ledger inconsistent " + point);
        expect(f.cmd(sleep_job(".05", "can-progress")).first == 0, "independent admission after " + point);
    }
    std::cout << "I5/I6/I12 13 kill points through startup, publication and terminal replay\n";
}

void recovery_transitions()
{
    {
        Fixture f;
        auto job = f.start(sleep_job("8", "orphan-replay"));
        const auto guard = f.from_queue(1, "guard");
        const auto launcher = f.from_queue(1, "launcher");
        expect(signal_to(guard, SIGKILL), "lose supervisor before orphan publication");
        f.wait(job);
        for (const auto* state : {"ORPHAN-ACCOUNTED", "ORPHAN-UNCERTAIN"}) {
            const auto observer = f.start({"queue"}, {{"LSCHED_TEST_POINT", "orphan-history"}});
            expect(signal_to(f.hit("orphan-history"), SIGKILL), "interrupt orphan accounting");
            f.wait(observer);
            const auto q = f.output({"queue", "--raw"});
            expect(contains(q, state) && contains(q, "booked_cpu=1"), "orphan replay lost its charge");
            fs::remove(f.root / "hit-orphan-history");
            if (std::string_view(state) == "ORPHAN-ACCOUNTED") {
                expect(signal_to(launcher, SIGKILL), "remove live orphan holder");
                until([&] { return !same(launcher); }, "orphan holder exit");
            }
        }
        expect(occurrences(f.output({"history"}), "\tORPHAN\t") == 2, "duplicate orphan event");
        f.output({"reconcile", "1", "--proof", "fixture tracked the sole launcher to its exit"});
    }
    {
        Fixture f;
        const auto req = sleep_job(".08", "ticket-replay");
        auto waiter = f.start(req, {{"LSCHED_FIXTURE_DISK", "HOLD"}, {"LSCHED_TEST_POINT", "waiting"}});
        expect(signal_to(f.hit("waiting"), SIGKILL), "interrupt waiting owner");
        f.wait(waiter);
        const auto reaper = f.start({"queue"}, {{"LSCHED_TEST_POINT", "ticket-history"}});
        expect(signal_to(f.hit("ticket-history"), SIGKILL), "interrupt ticket publication");
        f.wait(reaper);
        expect(contains(f.output({"queue", "--raw"}), "1 TICKET"), "ticket replay");
        waiter = f.start(req, {{"LSCHED_TEST_POINT", "reattach-history"}});
        expect(signal_to(f.hit("reattach-history"), SIGKILL), "interrupt acknowledged reattach");
        f.wait(waiter);
        expect(contains(f.output({"queue", "--raw"}), "1 TICKET"), "interrupted reattach changed sequence");
        expect(contains(f.output(req), "ADMIT 1"), "restored sequence failed");
    }
    std::cout << "I5/I9/I12 orphan, ticket and reattach event replay after observer or waiter loss\n";
}

void corrupt()
{
    Fixture f;
    auto job = f.start(sleep_job("2", "corrupt"));
    const auto launcher = f.from_queue(1, "launcher");
    const auto guard = f.from_queue(1, "guard");
    const auto path = f.root / "live/1/record";
    const auto original = read(path);
    write(path, "malformed");
    expect(contains(f.output({"queue", "--raw"}), "ORPHAN-UNCERTAIN unreadable-record"), "malformed held record was ignored");
    expect(signal_to(guard, SIGKILL) && signal_to(launcher, SIGKILL), "remove test holders");
    f.wait(job);
    until([&] { return !same(launcher); }, "launcher exited");
    expect(contains(f.output({"queue", "--raw"}), "HOLD corrupt-state"), "malformed free record was ignored");
    auto plausible = original;
    const auto first_field = plausible.find('\n') + 1;
    const auto status = plausible.find(' ', plausible.find(' ', first_field) + 1) + 1;
    plausible[status] = '5';
    write(path, plausible);
    expect(contains(f.output({"queue", "--raw"}), "HOLD corrupt-state"), "plausible corrupt terminal record was trusted");
    write(path, original);
    expect(contains(f.output({"queue", "--raw"}), "ORPHAN-UNCERTAIN"), "free token silently freed a charge");
    f.output({"reconcile", "1", "--proof", "restored record and verified the only launcher ended"});
    expect(contains(f.output({"queue", "--raw"}), "booked_cpu=0"), "reconciliation failed");
    std::cout << "I1/I10 held and free corruption and charged token loss\n";
}

void tickets()
{
    Fixture f;
    auto blocker = f.start(sleep_job("4", "block", {"-c", "12"}));
    f.from_queue(1, "launcher");
    auto a = f.start(sleep_job(".1", "a", {"--lane", "a"}), {{"LSCHED_TEST_POINT", "waiting"}});
    const auto stopped = f.hit("waiting");
    expect(signal_to(stopped, SIGSTOP), "stop ticket owner");
    expect(contains(f.output({"queue", "--raw"}, {{"LSCHED_TEST_TICK", "59000000000"}}), "2 WAITING"),
           "live waiter expired less than 60 seconds after heartbeat");
    const auto q = f.output({"queue", "--raw"}, {{"LSCHED_TEST_TICK", "61000000000"}});
    expect(contains(q, "2 TICKET"), "expired waiter still eligible");
    expect(signal_to(stopped, SIGKILL), "kill ticket owner");
    f.wait(a);
    auto reattach = f.start(sleep_job(".1", "a", {"--lane", "a"}));
    until([&] { return contains(read(f.children[reattach].log), "HOLD 2"); }, "same ticket ID on reattach");
    auto b = f.start(sleep_job(".1", "b", {"--lane", "b"}));
    until([&] { return contains(read(f.children[b].log), "cpu"); }, "queue contender");
    write(f.root / "priority.txt", "b\na\n");
    expect(f.cmd(sleep_job(".1", "a", {"--lane", "a"})).first != 0, "duplicate ticket attachment");
    const auto r0 = f.wait(blocker), r1 = f.wait(b), r2 = f.wait(reattach);
    expect(r0.first == 0 && r1.first == 0 && r2.first == 0, "priority or reattach failed " + r0.second + r1.second + r2.second);
    const auto h = f.output({"history"});
    expect(h.find("\tADMIT\t3\t") < h.find("\tADMIT\t2\t"), "priority edit was not applied");
    expect(occurrences(h, "\tREATTACH\t") == 1, "ticket reattach count");
    fs::remove(f.root / "go-waiting");
    fs::remove(f.root / "hit-waiting");
    auto dead = f.start(sleep_job(".1", "dead"), {{"LSCHED_FIXTURE_DISK", "HOLD"}, {"LSCHED_TEST_POINT", "waiting"}});
    expect(signal_to(f.hit("waiting"), SIGKILL), "kill held, unadmitted waiter");
    f.wait(dead);
    expect(contains(f.output({"queue", "--raw"}), "4 TICKET"), "dead waiter's ticket missing");
    expect(contains(f.output({"queue", "--raw"}, {{"LSCHED_TEST_TICK", "3540000000000"}}), "4 TICKET"), "ticket expired before 60 minutes");
    expect(!contains(f.output({"queue", "--raw"}, {{"LSCHED_TEST_TICK", "3660000000000"}}), "4 TICKET"), "expired ticket still retained");
    std::cout << "I8/I9 age decisions in core; stop, expiry, priority edit and unique reattach in CLI\n";
}

void lifecost()
{
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        Fixture f;
        if (scenario == 0) write(f.root / "priority.txt", "LIFECOST\nFACEMASK\nFORCESHADOW\nGEOMSELECT\n");
        if (scenario == 2) write(f.root / "priority.txt", "FACEMASK\nFORCESHADOW\nGEOMSELECT\nLIFECOST\n");
        const auto incumbent = f.start(sleep_job("1.5", "timing-incumbent", {"-p", "timing", "-t", "1m"}));
        f.from_queue(1, "launcher");
        const auto protected_job = f.start(sleep_job(".05", "protected-block",
                            {"--lane", "LIFECOST", "-p", "timing", "-t", "10m", "--mem", "3.5GiB"}));
        until([&] { return contains(read(f.children[protected_job].log), "HOLD 2 exclusive"); }, "LIFECOST queued");
        std::vector<std::size_t> peers;
        for (const std::string lane : {"FACEMASK", "FORCESHADOW", "GEOMSELECT"})
            peers.push_back(f.start({"peer-loop", binary, lane}, {}, self));
        expect(f.wait(incumbent).first == 0 && f.wait(protected_job).first == 0, "LIFECOST did not start");
        for (const auto peer : peers) expect(f.wait(peer).first == 0, "competitor failed");
        const auto history = f.output({"history"});
        const auto grant = history.find("\tADMIT\t2\tLIFECOST\t");
        expect(grant != history.npos, "protected booking missing");
        const auto prior = history.substr(0, grant);
        const auto bypass = occurrences(prior, "\tADMIT\t") - 1;
        expect(scenario == 2 ? bypass <= 4 : bypass == 0, "LIFECOST priority or ageing failed");
        expect(contains(history, "WAIT\tLIFECOST\texclusive\t"), "LIFECOST hold interval missing from history");
    }
    std::cout << "I8 LIFECOST three resubmitting timing lanes, first-slot priority and bounded ageing\n";
}

void explicit_exclusion()
{
    Fixture f;
    write(f.root / "priority.txt", "high\nlow\n");
    const auto blocker = f.start(sleep_job("4", "fills-machine", {"-c", "12"}));
    f.from_queue(1, "launcher");
    const auto solo = f.start(sleep_job("1.5", "solo", {"--exclusive", "--lane", "low"}));
    until([&] { return !read(f.children[solo].log).empty(); }, "exclusive submission");
    expect(contains(read(f.children[solo].log), "HOLD 2"), "explicit exclusive request was not queued");
    const auto high = f.start(sleep_job("1.1", "priority-first", {"--lane", "high"}));
    until([&] { return contains(read(f.children[high].log), "HOLD 3"); }, "high priority job waits");
    f.from_queue(3, "launcher");
    expect(contains(f.output({"queue", "--raw"}), "2 WAITING"), "exclusivity overrode dispatch priority");
    f.from_queue(2, "launcher");
    const auto later = f.start(sleep_job(".1", "after-exclusive", {"--lane", "high"}));
    until([&] { return contains(read(f.children[later].log), "HOLD 4 exclusive"); }, "peer waits behind exclusive job");
    const auto q = f.output({"queue", "--raw"});
    expect(contains(q, "booked_cpu=1 booked_GiB=0.125 jobs=1") && contains(q, "4 WAITING"),
           "waiting peer held resources or exclusive job accounting was inflated");
    expect(f.wait(blocker).first == 0 && f.wait(high).first == 0 && f.wait(solo).first == 0
           && f.wait(later).first == 0, "exclusive sequence failed");
    std::cout << "explicit exclusive: dispatch priority first, waiting uncharged, exclusive job alone\n";
}

void lifecycle()
{
    Fixture f;
    auto blocker = f.start(sleep_job("7", "resident"));
    const auto guard = f.from_queue(1, "guard");
    const auto launcher = f.from_queue(1, "launcher");
    expect(f.cmd({"cancel", "1"}, {{"LSCHED_TEST_BAD_VERSION", "1"}}).first != 0 && same(guard),
           "stale audit token signalled a supervisor");
    expect(f.cmd({"run", "--", self, "lock-fd"}).first == 0, "transaction FD leaked across exec");
    auto blocked = f.start(sleep_job(".1", "disk"), {{"LSCHED_FIXTURE_DISK", "HOLD"}, {"LSCHED_TEST_POINT", "waiting"}});
    const auto waiter = f.hit("waiting");
    expect(contains(read(f.children[blocked].log), "fixture"), "disk HOLD absent");
    expect(f.cmd(sleep_job(".1", "independent")).first == 0, "disk hold impeded independent job");
    expect(signal_to(waiter, SIGKILL), "stop disk waiter");
    f.wait(blocked);
    const auto nested = f.cmd({"run", "--", self, "ordered", binary});
    expect(nested.first == 0 && contains(nested.second, "nested under"), "nested run " + nested.second);
    auto adjacent = f.start(sleep_job("2", "adjacent"));
    until([&] { return contains(read(f.children[adjacent].log), "ADMIT"); }, "adjacent job");
    f.output({"cancel", "1"});
    expect(f.wait(blocker).first != 0 && !same(launcher), "normal cancel failed");
    expect(f.wait(adjacent).first == 0, "cancel affected adjacent job");
    std::cout << "I4/I11/I13 stale signal version, FD containment, disk gate, nesting and scoped cancel\n";
}

void nested_siblings()
{
    Fixture f;
    const auto mark = (f.root / "outer-marker").string();
    const auto parent = f.start({"run", "-c", "2", "--mem", "512MiB", "--", self, "helper", mark, "marker"});
    until([&] { return !read(mark).empty(); }, "outer reservation marker");
    const Env outer{{"LSCHED_RESERVATION", read(mark)}};
    const auto args = [](const std::string& mem, const std::string& cpu, const std::string& seconds) {
        return Args{"run", "--mem", mem, "-c", cpu, "--", "/bin/sleep", seconds};
    };
    const auto first = f.start(args("384MiB", "1", "2"), outer);
    f.from_queue(2, "launcher");
    const auto cpu = f.cmd(args("64MiB", "2", ".05"), outer);
    expect(cpu.first != 0 && contains(cpu.second, "nested-envelope-cpu"), "concurrent nested CPU oversubscription");
    const auto memory = f.cmd(args("256MiB", "1", ".05"), outer);
    expect(memory.first != 0 && contains(memory.second, "nested-envelope-memory"), "concurrent nested memory oversubscription");

    const auto second = f.start(args("128MiB", "1", "1"), outer);
    f.from_queue(3, "launcher");
    auto q = f.output({"queue", "--raw"});
    expect(occurrences(q, "nested_parent=1 ") == 2 && contains(q, "booked_cpu=2 booked_GiB=0.5 jobs=1"),
           "fitting children are counted twice or did not overlap");
    expect(f.wait(second).first == 0 && f.wait(first).first == 0, "fitting sibling exits");
    expect(f.cmd(args("512MiB", "2", ".05"), outer).first == 0, "clean child did not free its share");
    std::cout << "nested siblings: CPU and memory refusals, fitting overlap and clean release\n";

    const auto victim = f.start(args("512MiB", "2", "5"), outer);
    const auto launch = f.from_queue(5, "launcher");
    const auto guard = f.from_queue(5, "guard");
    expect(signal_to(guard, SIGSTOP) && signal_to(launch, SIGKILL), "pause proof and kill nested launcher");
    until([&] { return !same(launch); }, "nested launcher killed");
    const auto premature = f.cmd(args("128MiB", "1", ".05"), outer);
    expect(premature.first != 0 && contains(premature.second, "nested-envelope-cpu"),
           "nested share freed before closure proof");
    expect(signal_to(guard, SIGCONT) && f.wait(victim).first != 0, "finish killed leaf's proof");
    expect(f.cmd(args("512MiB", "2", ".05"), outer).first == 0, "proved killed child did not free its share");
    std::cout << "nested siblings: killed launcher remained charged until supervisor proved closure\n";

    const auto inner_mark = (f.root / "inner-marker").string();
    const auto inner = f.start({"run", "--mem", "256MiB", "--", self, "helper", inner_mark, "marker"}, outer);
    until([&] { return !read(inner_mark).empty(); }, "inner reservation marker");
    const Env inner_env{{"LSCHED_RESERVATION", read(inner_mark)}};
    const auto grandchild = f.start(args("256MiB", "1", "1"), inner_env);
    f.from_queue(8, "launcher");
    const auto depth_refusal = f.cmd(args("128MiB", "1", ".05"), inner_env);
    expect(depth_refusal.first != 0 && contains(depth_refusal.second, "nested-envelope-cpu"),
           "grandchild exceeded immediate parent");
    expect(f.cmd(args("256MiB", "1", ".05"), outer).first == 0,
           "grandchild was double charged against the ancestor");
    expect(f.wait(grandchild).first == 0, "grandchild exit");
    f.output({"cancel", "7"});
    expect(f.wait(inner).first != 0, "cancel inner reservation");
    const auto h = f.output({"history"});
    expect(occurrences(h, "\tENQ\t") == 1 && occurrences(h, "\tADMIT\t") == 1
           && !contains(q, "WAITING"), "nested submissions entered the admission queue");
    f.output({"cancel", "1"});
    expect(f.wait(parent).first != 0 && contains(f.output({"queue", "--raw"}), "booked_cpu=0"), "outer closure");
    std::cout << "nested siblings: depth two, immediate envelope and one machine admission\n";
}

void migration()
{
    Fixture f;
    const auto calendar = f.root / "legacy-data";
    const auto enabled = f.root / "legacy-enabled";
    write(enabled, "legacy accepting");
    const auto old = f.cmd({"run", "--", self, "legacy", f.root.string()});
    expect(old.first == 0 && contains(read(calendar), "legacy fixture row"), "legacy fixture before cutover");
    expect(contains(f.output({"queue", "--raw"}), "booked_cpu=0"), "fixture legacy writer stayed charged");
    const int fd = open(calendar.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);
    expect(fd >= 0, "open concurrent legacy append");
    write(f.root / "rewrite", "rewritten legacy row\n");
    fs::rename(f.root / "rewrite", calendar);
    expect(::write(fd, "lost append\n", 12) == 12 && !close(fd), "concurrent append");
    expect(!contains(read(calendar), "lost append"), "legacy lost-append control");
    fs::remove(enabled);
    const auto blocked = f.cmd({"run", "--", self, "legacy", f.root.string()});
    expect(blocked.first == 75 && !contains(read(calendar), "legacy fixture row"), "old fixture writer still active");
    expect(contains(f.output({"queue", "--raw"}), "booked_cpu=0"), "failed command stayed charged");
    expect(f.cmd(sleep_job(".01", "post-cutover")).first == 0, "single authoritative writer");
    std::cout << "I7 temporary coordinated cutover and old-inode lost append control\n";
}

void teardown()
{
    {
        Fixture f;
        const auto marker = (f.root / "escape").string();
        auto job = f.start({"run", "-t", "2s", "--", self, "helper", marker, "ignore"});
        until([&] { return !read(marker).empty(); }, "TERM-ignoring escape");
        const auto helper = process(std::atoi(read(marker).c_str()));
        f.known.push_back(helper);
        expect(helper.pid, "missing escape process");
        expect(f.wait(job).first != 0, "deadline did not request escalation");
        until([&] { return !same(helper); }, "TERM-ignoring escape received KILL");
        const auto q = f.output({"queue", "--raw"});
        expect(contains(q, "booked_cpu=0"), "observed guard stop did not release after teardown");
    }
    {
        Fixture f;
        const auto job = f.cmd(sleep_job(".05", "no-visibility"), {{"LSCHED_TEST_HIDE_PROCESSES", "1"}});
        expect(job.first == 0 && contains(f.output({"queue", "--raw"}), "ORPHAN-UNCERTAIN"), "incomplete visibility released charge");
        const Args attest{"reconcile", "1", "--proof", "fixture observed local leaf exit through waitpid"};
        expect(f.cmd(attest, {{"LSCHED_TEST_HIDE_PROCESSES", "1"}}).first != 0
               && contains(f.output({"queue", "--raw"}), "booked_cpu=1"),
               "reconcile released through persistent incomplete visibility");
        f.output(attest, {{"LSCHED_TEST_HIDE_PROCESSES", "once"}});
        expect(contains(f.output({"queue", "--raw"}), "booked_cpu=0"),
               "reconcile did not release after a fresh complete census");
    }
    {
        Fixture f;
        const auto stopped = f.start({"queue"}, {{"LSCHED_TEST_POINT", "transaction"}});
        const auto actor = f.hit("transaction");
        expect(signal_to(actor, SIGSTOP), "stop transaction holder");
        const auto waiting = f.start(sleep_job(".05", "after-lock"));
        std::this_thread::sleep_for(150ms);
        expect(!contains(read(f.children[waiting].log), "ADMIT"), "admitted through stopped transaction");
        expect(signal_to(actor, SIGKILL), "kill transaction holder");
        expect(f.wait(stopped).first != 0 && f.wait(waiting).first == 0, "kernel failed to release transaction");
    }
    std::cout << "I10/I11/I13 restricted visibility, escaped TERM-ignoring child and transaction-owner loss\n";
}

void ownership_prefix()
{
    for (const auto& [payload, declared] : std::vector<std::pair<Args, bool>>{
             {{"/bin/zsh", "-c", "exit 0", "new deck.toml"}, true},
             {{"/bin/sh", "-c", "exit 0", "new deck.toml"}, false},
             {{"/bin/zsh", "-c", "exit 0"}, false},
             {{"/bin/zsh", "-c"}, false},
             {{"/bin/zsh", "-c", ":"}, false}}) {
        Fixture f;
        write(f.root / "ownership.txt", "strict\nprefix \"/bin/zsh\" -c \"exit 0\"\n");
        Args job{"run", "--disk", "0", "--"};
        job.insert(job.end(), payload.begin(), payload.end());
        const auto result = f.cmd(job);
        expect(!declared || result.first == 0, "prefix fixture launcher failed");
        const auto q = f.output({"queue", "--raw"});
        const auto h = f.output({"history"});
        expect(contains(h, "\tFINISH\t1\t"), "prefix fixture did not finish");
        expect(declared ? contains(q, "booked_cpu=0") && contains(h, "certified local closure")
                        : contains(q, "ORPHAN-UNCERTAIN") && contains(q, "coverage=strict"),
               "unexpected prefix declaration match:\n" + h);
    }
    std::cout << "ownership prefix: exact executable and required argv matched, shorter and different argv refused\n";
}

void raw_mpi(const std::string& launcher, const std::string& rank)
{
    for (const bool background : {false, true}) {
        Fixture f;
        Args args{"run", "-n", "2", "--mem", "0.2GiB", "--disk", "0", "--"};
        if (background) args.insert(args.end(), {self, "background-mpi"});
        args.insert(args.end(), {launcher, "-np", "2", "-x", "SC_MPI_SECS", rank, "1"});
        const auto front = f.start(args, {{"LSCHED_FIXTURE_CWD", "1"}, {"SC_MPI_SECS", background ? "4" : "2"}});
        const auto l = f.from_queue(1, "launcher");
        if (background) {
            until([&] { return !read(f.root / "mpi-child").empty(); }, "raw MPI child launched");
            f.known.push_back(process(std::atoi(read(f.root / "mpi-child").c_str())));
        }
        for (const auto name : {"rank.0.log", "rank.1.log"}) {
            const auto path = f.root / name;
            until([&] { return contains(read(path), "after_allreduce=0"); }, "raw MPI collective", 8);
            std::istringstream in(read(path));
            std::string stamp, pid_text, fd, pgid, sid;
            in >> stamp >> pid_text >> fd >> pgid >> sid;
            const auto p = process(std::atoi(pid_text.substr(4).c_str()));
            expect(p.pid, "raw MPI rank identity");
            f.known.push_back(p);
            std::cout << "raw MPI " << (background ? "background " : "direct ") << name << ' '
                      << fd << ' ' << pgid << ' ' << sid << " launcher-session=" << l.pid << '\n';
            expect(fd == "fd71=-1" && sid == "sid=" + std::to_string(l.pid), "unexpected raw MPI FD or session");
        }
        if (background) {
            write(f.root / "release-launcher", "go");
            until([&] { return contains(f.output({"history"}), "launcher reaped"); }, "raw MPI launcher reaped");
            for (std::size_t i = 1; i < f.known.size(); ++i)
                expect(same(f.known[i]), "raw MPI actor ended before fence probe");
            expect(contains(f.output({"queue", "--raw"}), "booked_cpu=2"), "raw MPI lost its charge with live ranks");
        }
        expect(f.wait(front).first == 0, "raw MPI launcher exit");
        const auto h = f.output({"history"});
        expect(contains(f.output({"queue", "--raw"}), "ORPHAN-UNCERTAIN")
               && contains(h, "MPI launch requires an ownership declaration")
               && (!background || (contains(h, "waited_token=0") && contains(h, "waited_session=1"))),
               "raw MPI did not fail closed with expected evidence:\n" + h);
        const auto finish = h.find("FINISH");
        std::cout << h.substr(finish, h.find("ORPHAN", finish) - finish) << '\n';
        for (const auto p : f.known) until([&] { return !same(p); }, "raw MPI actor exit", 8);
        until([&] {
            return f.cmd({"reconcile", "1", "--proof", "fixture observed both ranks and launcher finish"}).first == 0;
        }, "complete raw MPI reconciliation probe", 8);
    }
}

void mpi_matrix(const std::string& launcher, const std::string& rank, const std::string& interposer)
{
    for (const std::string arm : {"controller-prefix", "natural", "term", "int", "kill", "guard-only", "front-only",
                                  "guard-launcher", "pre0", "pre1", "late", "single-rank", "helper",
                                  "before-open", "before-lock"}) {
        Fixture f;
        const bool controller = arm == "controller-prefix";
        const bool clean = controller || arm == "natural" || arm == "helper";
        const bool preattach = arm == "before-open" || arm == "before-lock";
        const bool partial = preattach || arm == "pre0" || arm == "pre1" || arm == "late";
        Args payload{self, "launch-mpi", launcher, "-n", "2", "-x", "LSCHED_RESERVATION",
                     "-x", "SC_MPI_SECS"};
        Env env{{"LSCHED_FIXTURE_CWD", "1"}, {"SC_MPI_SECS", "2"}};
        if (partial) {
            env["SC_FORK_EDGE"] = arm == "pre0" ? "1" : "2";
            env["LSCHED_FIXTURE_INTERPOSER"] = interposer;
        }
        if (preattach) {
            env["LSCHED_TEST_POINT"] = "attach-" + arm;
            payload.insert(payload.end(), {"-x", "LSCHED_TEST_POINT"});
        }
        if (arm == "helper") {
            env["SC_HELPER"] = "1";
            payload.insert(payload.end(), {"-x", "SC_HELPER"});
        }
        payload.insert(payload.end(), {binary, "attach", "--", rank, "1"});
        if (controller) {
            payload.erase(payload.begin() + 1);
            payload.insert(payload.begin() + 1, {"changing deck.toml", "--lsched-reentry=2:1:0.2GiB"});
            std::ostringstream contract;
            contract << "prefix " << std::quoted(self) << '\n';
            write(f.root / "ownership.txt", contract.str());
        } else {
            f.certify(payload);
        }
        Args job{"run", "-n", "2", "--mem", "0.2GiB", "--disk", "0", "-t", "9s", "--"};
        job.insert(job.end(), payload.begin(), payload.end());
        const auto front = f.start(job, env);
        std::cout << "MPI " << arm << ' ' << std::flush;
        const auto l = f.from_queue(1, "launcher");
        const auto g = f.from_queue(1, "guard");
        auto actor_marker = [&](const std::string& name) {
            pid_t pid = 0;
            until([&] { std::istringstream in(read(f.root / name)); return bool(in >> pid); }, name, 8);
            const auto p = process(pid);
            expect(p.pid, "missing MPI test actor " + name);
            f.known.push_back(p);
            return p;
        };
        if (partial) {
            actor_marker("before-fork-1");
            if (arm != "pre0") {
                expect(signal_to(l, SIGCONT), "advance launcher to fork 2");
                actor_marker("before-fork-2");
                if (preattach) f.hit("attach-" + arm);
                else actor_marker("entered.0");
            }
            expect(signal_to(l, SIGKILL), "stop partially started launcher");
            if (preattach || arm == "late") expect(signal_to(g, SIGKILL), "lose partial startup supervisor");
            expect(contains(f.output({"queue", "--raw"}), "booked_cpu=2"), "partial startup lost its charge");
            if (preattach) f.resume("attach-" + arm);
        } else {
            const auto rank0 = actor_marker("entered.0");
            actor_marker("entered.1");
            until([&] {
                return contains(read(f.root / "rank.0.log"), "after_allreduce=0")
                    && contains(read(f.root / "rank.1.log"), "after_allreduce=0");
            }, "initial collectives", 8);
            for (const auto name : {"rank.0.log", "rank.1.log"})
                expect(contains(read(f.root / name), "fd71=0"), "MPI rank did not inherit the attached token");
            if (arm == "guard-only" || arm == "guard-launcher")
                expect(signal_to(g, SIGKILL), "lose MPI supervisor");
            if (arm == "front-only") expect(signal_to(f.children[front].process, SIGKILL), "lose MPI front");
            if (arm == "single-rank") expect(signal_to(rank0, SIGKILL), "lose one MPI rank");
            if (arm == "term" || arm == "int" || arm == "kill" || arm == "guard-launcher")
                expect(signal_to(l, arm == "term" ? SIGTERM : arm == "int" ? SIGINT : SIGKILL), "signal MPI launcher");
            if (arm == "helper") {
                write(f.root / "allow-helper", "go");
                actor_marker("helper");
            }
            expect(contains(f.output({"queue", "--raw"}), "booked_cpu=2") || arm == "term" || arm == "int",
                   "live MPI lost its charge");
        }
        const auto outcome = f.wait(front);
        if (clean)
            expect(outcome.first == 0, "MPI launcher failed " + outcome.second);
        for (const auto p : f.known) {
            if (clean || arm == "front-only")
                until([&] { return !same(p); }, "natural MPI actor exit", 8);
            else if (same(p)) signal_to(p, SIGKILL);
        }
        for (const auto p : f.known) until([&] { return !same(p); }, "MPI actor cleanup", 8);
        const auto q = f.output({"queue", "--raw"});
        if (clean || arm == "front-only") {
            expect(contains(q, "booked_cpu=0"), "complete MPI drain did not release");
            if (controller) expect(contains(f.output({"history"}), "certified local closure"), "missing MPI END proof");
        } else if (contains(q, "booked_cpu=2")) {
            f.output({"reconcile", "1", "--proof", "fixture confirmed all local launcher, rank, helper and startup actors exited"});
        }
        if (preattach) expect(!fs::exists(f.root / "entered.0"), "unverified late rank entered MPI");
        std::cout << "passed\n";
    }
}

void faults()
{
    Fixture f;
    const auto full = f.cmd(sleep_job(".05", "cannot-store"), {{"LSCHED_TEST_FULL", "pending"}});
    expect(full.first != 0 && contains(full.second, "No space left"), "full store injected");
    expect(!contains(f.output({"queue", "--raw"}), "WAITING"), "failed enqueue exposed waiter");
    auto job = f.start(sleep_job("5", "boot"));
    const auto guard = f.from_queue(2, "guard");
    const auto launch = f.from_queue(2, "launcher");
    expect(signal_to(guard, SIGKILL) && signal_to(launch, SIGKILL), "remove all holders");
    f.wait(job);
    until([&] { return !same(launch); }, "all holders ended");
    expect(contains(f.output({"queue", "--raw"}, {{"LSCHED_TEST_WALL", "-3600"}}), "ORPHAN-UNCERTAIN"),
           "clock step or current-boot token loss released a reservation");
    expect(contains(f.output({"queue", "--raw"}, {{"LSCHED_TEST_BOOT", "different-fixture-boot"}}), "booked_cpu=0"),
           "certified local reboot did not release");
    expect(f.cmd(sleep_job(".01", "after-boot"), {{"LSCHED_TEST_WALL", "-86400"}}).first == 0, "start after clock step");
    expect(contains(f.output({"history"}), "3-1-ADMIT"), "sequence rolled back");
    std::cout << "I12 ENOSPC write error, wall steps, all holders lost and verified different boot\n";
}

void execution_clock()
{
    Fixture f;
    const auto blocker = f.start(sleep_job("3.5", "occupies", {"-c", "12"}));
    f.from_queue(1, "launcher");
    const auto short_job = f.start(sleep_job("1.1", "short-after-wait", {"-t", "2s"}));
    until([&] { return contains(f.output({"queue"}), "short-after-wait")
                    && fs::exists(f.root / "waiting/2"); }, "waiter visible");
    const bool waiting_time = contains(f.output({"queue"}), "WAIT TIME");
    f.from_queue(2, "launcher");
    std::istringstream view(f.output({"queue"}));
    std::string elapsed;
    for (std::string line; std::getline(view, line);) {
        if (!contains(line, "short-after-wait")) continue;
        std::istringstream row(line);
        std::string column;
        for (int i = 0; i < 8; ++i) row >> column;
        row >> elapsed;
    }
    expect(f.wait(blocker).first == 0 && f.wait(short_job).first == 0,
           "waiting consumed a job's runtime limit");
    const auto long_job = f.start(sleep_job("5", "execution-overrun", {"-t", "1s"}));
    expect(f.wait(long_job).first != 0, "overrun survived limit");
    const auto history = f.output({"history"});
    expect(contains(history, "\tSTOP\t3\tlocal\texecution-overrun\tjob\t1\t134217728\tlimit")
           && contains(history, "\tEND\t3\t")
           && contains(f.output({"queue", "--raw"}), "booked_cpu=0"), "execution limit failed to release");
    expect(elapsed == "0:00" || elapsed == "0:01", "TIME included enqueue wait: " + elapsed);
    expect(waiting_time, "WAIT TIME missing from queued table");
    std::cout << "execution clock: queued over limit, ran below limit, overrun stopped and retired\n";
}

void cancel_waiting()
{
    Fixture f;
    const auto disk_hold = Env{{"LSCHED_FIXTURE_DISK", "HOLD"}};
    const auto dead = f.start(sleep_job(".1", "dead-waiter"), disk_hold);
    until([&] { return contains(read(f.children[dead].log), "HOLD 1"); }, "dead waiter enqueued");
    expect(signal_to(f.children[dead].process, SIGTERM), "terminate waiting client");
    expect(f.wait(dead).first != 0, "terminated client exited successfully");
    const auto ticket = f.output({"queue", "--raw"});
    expect(contains(ticket, "1 TICKET") && contains(ticket, "booked_cpu=0"), "dead waiter charged");
    expect(f.cmd(sleep_job(".1", "after-dead", {"-c", "12"})).first == 0, "dead waiter blocked full CPU");

    const auto live = f.start(sleep_job(".1", "cancel-waiter"), disk_hold);
    until([&] { return contains(read(f.children[live].log), "HOLD 3"); }, "live waiter enqueued");
    const auto cancelled = f.cmd({"cancel", "3"});
    if (cancelled.first) {
        signal_to(f.children[live].process, SIGTERM);
        f.wait(live);
    }
    expect(cancelled.first == 0, "waiting cancel failed: " + cancelled.second);
    expect(f.wait(live).first != 0, "cancelled waiter ran");
    f.output({"cancel", "1"});
    const auto q = f.output({"queue", "--raw"});
    expect(!contains(q, "3 WAITING") && !contains(q, "1 TICKET") && contains(q, "booked_cpu=0"),
           "cancel left a wait record or charge");
    std::cout << "waiting cancel: removed live waiter and reattach ticket by ID\n";
}

void measured_cpu()
{
    Fixture f;
    const auto marker = f.root / "burner";
    const auto job = f.start({"run", "-c", "4", "--", self, "burn-cpu", marker.string()});
    f.from_queue(1, "launcher");
    until([&] { return !read(marker).empty(); }, "CPU worker entered");
    f.known.push_back(process(std::stoi(read(marker))));
    std::string view;
    double cores = 0;
    until([&] {
        view = f.output({"queue", "--raw"});
        const auto at = view.find(" used_cpu=");
        expect(at != view.npos, "queue omitted measured CPU");
        cores = std::atof(view.c_str() + at + 10);
        return cores >= 0.25 && cores <= 1.25;
    }, "one busy child measured against four declared CPUs", 8);
    const auto total_at = view.find(" measured_cpu=");
    expect(contains(view, "cpu=4 ") && contains(view, "booked_cpu=4")
           && total_at != view.npos && std::atof(view.c_str() + total_at + 14) == cores
           && contains(view, "unmeasured_jobs=0"),
           "queue lost the declaration or measured total");
    const auto table = f.output({"queue"});
    expect(contains(table, "DECL") && contains(table, "USED") && contains(table, "Reserved: 4 of ")
           && contains(table, "Measured: "), "table omitted the CPU comparison");
    std::this_thread::sleep_for(1s);
    write(marker.string() + ".go", "go");
    expect(f.wait(job).first == 0, "CPU worker failed");
    const auto history = f.output({"history"});
    const auto finish_at = history.find("\tFINISH\t1\t");
    expect(finish_at != history.npos, "CPU worker did not finish");
    const auto finish = history.substr(finish_at, history.find('\n', finish_at) - finish_at);
    const auto mean_at = finish.find("declared_cpu=4 mean_cpu=");
    const auto peak_at = finish.find(" peak_cpu=");
    expect(mean_at != finish.npos && std::atof(finish.c_str() + mean_at + 24) >= 0.25
           && peak_at != finish.npos && std::atof(finish.c_str() + peak_at + 10) >= 0.25
           && contains(finish, "over-declared-cpu"), "FINISH omitted CPU accounting");
    std::cout << "measured CPU: " << cores << " cores with 4 reserved, "
              << finish.substr(finish.find("declared_cpu="), finish.find(" visibility=") - finish.find("declared_cpu="))
              << '\n';
}

void guard_group()
{
    Fixture f;
    const auto marker = f.root / "group-child";
    const auto job = f.start({"run", "-J", "guard-group", "--mem", "128MiB",
                              "--", self, "helper", marker.string(), "group-keep"},
                             {{"LSCHED_FIXTURE_GROUP", "1"}});
    f.from_queue(1, "guard");
    const auto launcher = f.from_queue(1, "launcher");
    until([&] { return !read(marker).empty(); }, "payload started before group kill");
    f.known.push_back(process(std::stoi(read(marker))));
    const auto front = f.children[job].process;
    expect(same(front) && getpgid(front.pid) == front.pid && front.pid != getpgrp(),
           "fixture submitter group is not isolated");
    expect(kill(-front.pid, SIGKILL) == 0 && f.wait(job).first == 128 + SIGKILL,
           "fixture submitter group survived SIGKILL");
    expect(same(launcher), "payload exited with submitter group");
    write(marker.string() + ".go", "go");
    std::string view;
    until([&] {
        view = f.output({"queue", "--raw"});
        return contains(view, "booked_cpu=0") || contains(view, "ORPHAN-");
    }, "guard completion after group kill");
    const auto history = f.output({"history"});
    expect(contains(history, "\tFINISH\t1\tlocal\tguard-group\tjob\t1\t134217728\tnormal status=0")
           && contains(history, "\tEND\t1\t") && contains(view, "booked_cpu=0")
           && !contains(history, "\tORPHAN\t") && !same(launcher),
           "submitter group kill prevented normal FINISH and release\n" + view);

    const auto stopped = f.start(sleep_job("10", "direct-stop"));
    f.from_queue(2, "launcher");
    expect(signal_to(f.children[stopped].process, SIGTERM) && f.wait(stopped).first != 0
           && contains(f.output({"history"}), "\tSTOP\t2\tlocal\tdirect-stop\tjob\t1\t134217728\tsignal")
           && contains(f.output({"queue", "--raw"}), "booked_cpu=0"),
           "direct TERM no longer reached the isolated guard");
    std::cout << "guard group: submitter group killed, payload finished and released, direct TERM relayed\n";
}
}

void wide_job()
{
    Fixture f;
    // A shell payload has no provable end, as nearly every real job.
    const auto job = [](const std::string& duration, std::string name, Args args) {
        args = sleep_job(duration, std::move(name), std::move(args));
        args.resize(args.size() - 2);
        args.insert(args.end(), {"/bin/sh", "-c", "sleep " + duration + "; :"});
        return args;
    };
    std::vector<std::size_t> small;
    const auto submit = [&] {
        // Staggered lengths, so that eight CPUs never fall free at once by chance.
        small.push_back(f.start(job(std::to_string(1 + .3 * (small.size() % 7)),
                                    "small-" + std::to_string(small.size()), {"-t", "1m"})));
    };
    for (unsigned i = 0; i < 6; ++i) submit();
    f.from_queue(6, "launcher");
    const auto wide = f.start(job(".3", "wide", {"-c", "8", "-t", "1m"}));
    until([&] { return contains(read(f.children[wide].log), "HOLD 7 cpu"); }, "wide job waits");
    until([&] {
        const auto history = f.output({"history"});
        if (contains(history, "\tADMIT\t7\t")) return true;
        while (small.size() < occurrences(history, "\tADMIT\t") + 5) submit(); // There are always small jobs waiting.
        return false;
    }, "wide job admitted under continuous arrivals", 40);
    expect(f.wait(wide).first == 0, "wide job failed");
    for (const auto child : small) expect(f.wait(child).first == 0, "small job lost behind the wide job");

    const auto before = f.start(job("240", "steady", {"-c", "5", "-t", "5m"}));
    const auto first = small.size() + 2;
    f.from_queue(first, "launcher");
    const auto again = f.start(job(".1", "wide-again", {"-c", "8", "-t", "1m"}));
    until([&] { return contains(read(f.children[again].log), "HOLD " + std::to_string(first + 1) + " cpu"); }, "second wide job waits");
    const auto age = [&] {
        std::vector<std::size_t> runs;
        for (unsigned i = 0; i < 30; ++i) runs.push_back(f.start(job("0", "age-" + std::to_string(i), {})));
        for (const auto run : runs) expect(f.wait(run).first == 0, "ageing admission");
    };
    age();
    // Beside the protected job there is room for four CPUs: one goes ahead, five of the seven free ones do not.
    expect(f.cmd(job("0", "beside", {})).first == 0, "harmless newcomer held back");
    const auto held = f.start(job("0", "held", {"-c", "5"}));
    until([&] { return contains(read(f.children[held].log), "drain"); }, "newcomer held for the protected job");
    // A killed launcher does not cost the protected job its room if the job is resubmitted at once.
    const auto id = std::to_string(first + 1);
    expect(signal_to(f.children[again].process, SIGKILL), "kill the protected waiter");
    until([&] { return contains(f.output({"queue", "--raw"}), id + " TICKET"); }, "protected waiter's ticket");
    std::this_thread::sleep_for(std::chrono::seconds(2));
    const auto resumed = f.start(job(".1", "wide-again", {"-c", "8", "-t", "1m"}));
    until([&] { return contains(read(f.children[resumed].log), "HOLD " + id + " drain"); }, "resubmitted wide job waits");
    std::this_thread::sleep_for(std::chrono::seconds(1));
    expect(occurrences(f.output({"history"}), "\tADMIT\t" + std::to_string(first + 33) + "\t") == 0,
           "newcomer took the room of a resubmitted job");
    // Without a resubmission the room is free again after 60 seconds.
    for (const auto child : {held, resumed}) expect(signal_to(f.children[child].process, SIGKILL), "kill waiters");
    for (const auto child : {again, held, resumed}) f.wait(child);
    until([&] { return occurrences(f.output({"queue", "--raw"}), " TICKET ") == 2; }, "tickets of both waiters");
    expect(f.cmd(job("0", "late", {"-c", "5"}), {{"LSCHED_TEST_TICK", "61000000000"}}).first == 0, "lost launcher kept the room");
    // Cancelling the protected job frees the room at once.
    const auto last = f.start(job(".1", "wide-again", {"-c", "8", "-t", "1m"}));
    until([&] { return contains(read(f.children[last].log), "HOLD " + id + " drain"); }, "wide job waits once more");
    const auto newcomer = f.start(job("0", "held", {"-c", "5"}));
    until([&] { return contains(read(f.children[newcomer].log), "drain"); }, "newcomer held once more");
    f.output({"cancel", id});
    expect(f.wait(newcomer).first == 0 && f.wait(last).first != 0, "cancelled wide job kept its room");
    expect(contains(f.output({"queue", "--raw"}), "booked_cpu=5"), "steady job ended before the check");

    // The room also stays reserved if it falls free while the launcher is lost.
    const auto third = f.start(job(".1", "wide-third", {"-c", "8", "-t", "1m"}));
    until([&] { return contains(read(f.children[third].log), "cpu"); }, "third wide job waits");
    age();
    const auto behind = f.start(job("0", "behind", {"-c", "5"}));
    until([&] { return contains(read(f.children[behind].log), "drain"); }, "newcomer held behind the third job");
    expect(signal_to(f.children[third].process, SIGKILL), "kill the third waiter");
    f.wait(third);
    until([&] { return contains(f.output({"queue", "--raw"}), " TICKET "); }, "third ticket");
    f.output({"cancel", std::to_string(first)});
    f.wait(before);
    std::this_thread::sleep_for(std::chrono::seconds(3));
    expect(!contains(read(f.children[behind].log), "ADMIT"), "newcomer took the free room of a lost job");
    expect(f.cmd(job(".1", "wide-third", {"-c", "8", "-t", "1m"})).first == 0 && f.wait(behind).first == 0,
           "resubmitted job and newcomer end in turn");
    std::cout << "wide job: admitted under continuous small arrivals; its room survives a resubmission and ends with a cancel\n";
}

int main(int argc, char** argv)
{
    if (fs::path(argv[0]).filename() == "machine-disk-gate") {
        const bool hold = std::getenv("LSCHED_FIXTURE_DISK");
        std::cout << "DISK fixture " << (hold ? "hold" : "admit") << '\n';
        return hold ? 1 : 0;
    }
    if (argc > 3 && std::string_view(argv[2]) == "--lsched-reentry=2:1:0.2GiB") {
        execv(argv[3], argv + 3);
        return 127;
    }
    if (argc > 1 && (std::string_view(argv[1]) == "helper" || std::string_view(argv[1]) == "emit"
                     || std::string_view(argv[1]) == "burn-cpu"
                     || std::string_view(argv[1]) == "lock-fd" || std::string_view(argv[1]) == "launch-mpi"
                     || std::string_view(argv[1]) == "ordered" || std::string_view(argv[1]) == "legacy"
                     || std::string_view(argv[1]) == "fd-report"
                     || std::string_view(argv[1]) == "background-mpi"
                     || std::string_view(argv[1]) == "peer-loop")) return actor(argc, argv);
    try {
        expect(argc == 2 || argc == 3 || (argc == 6 && std::string_view(argv[2]) == "--mpi"),
               "usage: integration path/to/lsched-test [--clock|--cancel|--exclusive|--wide|--cpu|--guard-group|--mpi prterun rank interposer]");
        binary = fs::absolute(argv[1]).string();
        self = fs::absolute(argv[0]).string();
        std::cout << std::unitbuf;
        if (argc == 6) {
            raw_mpi(fs::absolute(argv[3]).string(), fs::absolute(argv[4]).string());
            mpi_matrix(fs::absolute(argv[3]).string(), fs::absolute(argv[4]).string(), fs::absolute(argv[5]).string());
            return 0;
        }
        if (argc == 3) {
            const auto test = std::string_view(argv[2]);
            if (test == "--clock") execution_clock();
            else if (test == "--cancel") cancel_waiting();
            else if (test == "--exclusive") explicit_exclusion();
            else if (test == "--wide") wide_job();
            else if (test == "--cpu") measured_cpu();
            else if (test == "--guard-group") guard_group();
            else throw std::runtime_error("unknown integration case");
            return 0;
        }
        execution_clock();
        cancel_waiting();
        explicit_exclusion();
        wide_job();
        measured_cpu();
        guard_group();
        caps();
        classes();
        drain_lost();
        helpers();
        ownership_prefix();
        attachment();
        transitions();
        recovery_transitions();
        corrupt();
        tickets();
        lifecost();
        lifecycle();
        nested_siblings();
        migration();
        teardown();
        faults();
    } catch (const std::exception& e) {
        std::cerr << "integration: " << e.what() << '\n';
        return 1;
    }
}
