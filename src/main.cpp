#include "accounting.hpp"
#include "guard.hpp"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fcntl.h>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace lsched {
namespace {
constexpr std::string_view usage_text =
    "lsched run [-n N] [-c N] [--mem SIZE] [-t LIMIT] [--estimate TIME]\n"
    "           [-p job|timing|baseline] [--exclusive] [-J NAME] [--lane LABEL] [--disk GiB] [--strict-closure] -- program [args...]\n"
    "lsched queue [--raw] | history | cancel ID | reconcile ID --proof TEXT\n"
    "lsched attach -- program [args...]\n";

[[noreturn]] void bad(std::string what) { throw std::invalid_argument(std::move(what)); }

std::uint64_t integer(std::string_view s)
{
    std::uint64_t value = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (ec != std::errc{} || end != s.data() + s.size()) bad("invalid integer " + std::string(s));
    return value;
}
long double decimal(std::string_view text)
{
    if (text.empty() || text.find_first_not_of("0123456789.") != std::string_view::npos)
        bad("invalid decimal " + std::string(text));
    const std::string input(text);
    char* end = nullptr;
    errno = 0;
    const auto x = strtold(input.c_str(), &end);
    if (errno || end != input.c_str() + input.size() || end == input.c_str() || !std::isfinite(x))
        bad("invalid decimal " + input);
    return x;
}
std::uint64_t memory(std::string_view s)
{
    const auto unit_at = s.find_first_not_of("0123456789.");
    if (unit_at == std::string_view::npos) bad("--mem needs a unit suffix");
    std::string unit(s.substr(unit_at));
    for (auto& c : unit) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    std::uint64_t multiplier = 0;
    if (unit == "B") multiplier = 1;
    else if (unit == "K" || unit == "KB" || unit == "KIB") multiplier = 1ULL << 10;
    else if (unit == "M" || unit == "MB" || unit == "MIB") multiplier = 1ULL << 20;
    else if (unit == "G" || unit == "GB" || unit == "GIB") multiplier = gib;
    else if (unit == "T" || unit == "TB" || unit == "TIB") multiplier = 1ULL << 40;
    else bad("unknown --mem suffix " + unit);
    const auto bytes = std::ceil(decimal(s.substr(0, unit_at)) * multiplier);
    if (bytes < 1 || bytes > 16 * gib) bad("--mem outside machine limits");
    return static_cast<std::uint64_t>(bytes);
}
Tick duration(std::string_view s)
{
    constexpr std::uint64_t max = std::numeric_limits<Tick>::max() / second / 2;
    std::uint64_t value = 0;
    if (s.find(':') != std::string_view::npos) {
        std::vector<std::uint64_t> parts;
        for (;;) {
            const auto colon = s.find(':');
            parts.push_back(integer(s.substr(0, colon)));
            if (colon == std::string_view::npos) break;
            s.remove_prefix(colon + 1);
        }
        if (parts.size() > 3) bad("invalid time");
        for (std::size_t i = 0; i < parts.size(); ++i) {
            if ((i && parts[i] >= 60) || value > max / 60 || parts[i] > max - value * 60) bad("invalid time");
            value = value * 60 + parts[i];
        }
    } else {
        unsigned unit = 60;
        if (s.ends_with('s')) unit = 1;
        if (s.ends_with('h')) unit = 3600;
        if (s.ends_with('s') || s.ends_with('m') || s.ends_with('h')) s.remove_suffix(1);
        value = integer(s);
        if (value > max / unit) bad("time is too large");
        value *= unit;
    }
    if (!value) bad("time must be positive");
    return static_cast<Tick>(value) * second;
}

struct Run {
    Record record;
    std::string disk = "1";
    bool strict = false;
    char** argv = nullptr;
};
Run arguments(int argc, char** argv)
{
    Run run;
    run.record.lane = "local";
    std::uint64_t tasks = 1, cpus = 1;
    int i = 2;
    for (; i < argc; ++i) {
        std::string_view option(argv[i]);
        if (option == "--") { ++i; break; }
        if (option == "--strict-closure") { run.strict = true; continue; }
        if (option == "--exclusive") { run.record.request.exclusive = true; continue; }
        if (!option.starts_with('-')) break;
        if (option == "--help" || option == "-h") {
            std::cout << usage_text;
            std::exit(0);
        }
        const auto equal = option.find('=');
        auto flag = option.substr(0, equal);
        auto value = equal == std::string_view::npos ? std::string_view{} : option.substr(equal + 1);
        if (equal == std::string_view::npos && flag.size() > 2 && flag[1] != '-'
            && std::string_view("nctpJ").find(flag[1]) != std::string_view::npos) {
            value = flag.substr(2);
            flag = flag.substr(0, 2);
        }
        if (flag != "-n" && flag != "--ntasks" && flag != "-c" && flag != "--cpus-per-task"
            && flag != "-p" && flag != "--partition" && flag != "-J" && flag != "--job-name"
            && flag != "-t" && flag != "--time" && flag != "--estimate" && flag != "--mem"
            && flag != "--lane" && flag != "--owner" && flag != "--disk") bad("unsupported option " + std::string(flag));
        if (value.empty() && equal == std::string_view::npos && i + 1 < argc) value = argv[++i];
        if (value.empty() || value.starts_with('-')) bad("missing or invalid value for " + std::string(flag));
        if (flag == "-n" || flag == "--ntasks") tasks = integer(value);
        else if (flag == "-c" || flag == "--cpus-per-task") cpus = integer(value);
        else if (flag == "-t" || flag == "--time") run.record.request.limit = duration(value);
        else if (flag == "--estimate") run.record.request.estimate = duration(value);
        else if (flag == "--mem") run.record.request.bytes = memory(value);
        else if (flag == "-J" || flag == "--job-name") run.record.label = value;
        else if (flag == "--lane" || flag == "--owner") run.record.lane = value;
        else if (flag == "--disk") {
            decimal(value);
            run.disk = value;
        } else {
            if (value == "job") run.record.request.kind = Class::job;
            else if (value == "timing") run.record.request.kind = Class::timing;
            else if (value == "baseline") run.record.request.kind = Class::baseline;
            else bad("unknown partition " + std::string(value));
        }
    }
    if (i >= argc) bad("run requires a command");
    if (!tasks || !cpus || tasks > 12 || cpus > 12 || tasks * cpus > 12) bad("declared cpu outside machine limits");
    run.record.request.cpu = static_cast<unsigned>(tasks * cpus);
    run.argv = argv + i;
    if (run.record.label.empty()) run.record.label = "run-" + std::to_string(getpid());
    if (!safe_label(run.record.lane) || !safe_label(run.record.label)) bad("invalid lane or job name");
    std::ostringstream command;
    for (char** a = run.argv; *a; ++a) command << std::quoted(*a) << ' ';
    run.record.command = command.str();
    return run;
}
fs::path gate_path()
{
    const char* path = getenv("PATH");
    if (path) {
        std::istringstream paths(path);
        for (std::string dir; std::getline(paths, dir, ':');) {
            const auto candidate = fs::path(dir.empty() ? "." : dir) / "machine-disk-gate";
            if (access(candidate.c_str(), X_OK) == 0) return fs::absolute(candidate);
        }
    }
    if (const char* home = getenv("HOME")) {
        const auto candidate = fs::path(home) / ".local/bin/machine-disk-gate";
        if (access(candidate.c_str(), X_OK) == 0) return candidate;
    }
    return {};
}
std::pair<bool, std::string> disk_gate(const fs::path& gate, const std::string& need)
{
    if (gate.empty()) return {true, {}};
    int pipes[2];
    if (pipe(pipes)) throw std::runtime_error("disk gate pipe failed");
    Fd rd(pipes[0]), wr(pipes[1]);
    const auto pid = fork();
    if (pid < 0) throw std::runtime_error("disk gate fork failed");
    if (!pid) {
        rd.close();
        if (dup2(wr.value, STDOUT_FILENO) < 0) _exit(125);
        if (wr.value != STDOUT_FILENO) wr.close();
        execl(gate.c_str(), gate.c_str(), need.c_str(), static_cast<char*>(nullptr));
        _exit(125);
    }
    wr.close();
    std::string output;
    char buffer[512];
    for (;;) {
        const auto n = read(rd.value, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (output.size() < 4096) output.append(buffer, static_cast<std::size_t>(n));
    }
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
    int status = 0;
    pid_t result;
    do { result = waitpid(pid, &status, 0); } while (result < 0 && errno == EINTR);
    return {result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, output};
}
int run(int argc, char** argv)
{
    auto job = arguments(argc, argv);
    if (getenv("LSCHED_RESERVATION")) return run_nested(std::move(job.record), job.disk, job.argv, job.strict);
    Store store;
    if (!valid(store.config, job.record.request))
        bad("invalid declaration or missing time limit (timing and baseline require at most 15 minutes)");
    job.record.front = identity(getpid());
    if (!job.record.front.pid) throw std::runtime_error("submitter identity unavailable");
    job.record.coverage = coverage(store, job.argv, job.strict);
    job.record.request.enforceable = job.record.coverage == Coverage::leaf;
    const auto gate = gate_path();
    auto handle = enqueue(store, std::move(job.record));
    fault("enqueued", store.root);
    std::string last;
    for (;;) {
        if (interrupted()) return 130;
        const auto health = observe(store);
        const auto sampled = now();
        const auto [disk, report] = disk_gate(gate, job.disk);
        const auto result = kernel();
        auto attempt = evaluate(store, handle.id, health, disk, result.pressure == 1
                                && result.swapouts != std::numeric_limits<std::uint64_t>::max(), sampled);
        if (attempt.reservation) {
            handle.token.close();
            std::cerr << "ADMIT " << handle.id;
            if (!report.empty()) std::cerr << ' ' << report;
            std::cerr << '\n';
            return launch(store, *attempt.reservation, std::move(attempt.token), job.disk, job.argv);
        }
        if (attempt.decision.reason == Reason::missing) throw std::runtime_error("waiter expired or cancelled");
        auto reason = std::string(name(attempt.decision.reason));
        if (!disk && !report.empty()) reason = report;
        if (reason != last) {
            std::cerr << "HOLD " << handle.id << ' ' << reason << '\n';
            last = std::move(reason);
        }
        fault("waiting", store.root);
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}
}
}

int main(int argc, char** argv)
{
    using namespace lsched;
    const auto command = argc > 1 ? std::string_view(argv[1]) : std::string_view();
    try {
        if (command == "-h" || command == "--help") {
            std::cout << usage_text;
            return 0;
        }
        if (command == "attach") {
            if (argc < 4 || std::string_view(argv[2]) != "--") bad("attach requires -- and a command");
            return attach(argv + 3);
        }
        install_handlers();
        if (command == "run") return run(argc, argv);
        const bool raw = argc == 3 && std::string_view(argv[2]) == "--raw";
        if ((command == "queue" && (argc == 2 || raw)) || (command == "history" && argc == 2)) {
            Store store;
            if (command == "queue") queue_report(store, observe(store, true), std::cout, raw);
            else history(store, std::cout);
            return 0;
        }
        if (command == "cancel" && argc == 3) {
            Store store;
            if (cancel(store, integer(argv[2]))) return 0;
            throw std::runtime_error("no signalable live supervisor for that job");
        }
        if (command == "reconcile" && argc == 5 && std::string_view(argv[3]) == "--proof" && *argv[4]) {
            Store store;
            if (reconcile(store, integer(argv[2]), argv[4])) return 0;
            throw std::runtime_error("reservation still has live or unresolved recorded actors");
        }
        if (command.empty()) bad(std::string(usage_text));
        bad("unsupported command or arguments " + std::string(command));
    } catch (const std::invalid_argument& e) {
        std::cerr << "lsched: " << e.what() << '\n';
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "lsched: " << e.what() << '\n';
        return command == "attach" ? 125 : 1;
    }
}
