#include "state.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <thread>
#include <unistd.h>

namespace lsched {
namespace {
constexpr std::size_t max_record = 16 * 1024 * 1024;
constexpr int regular_flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;

std::string digest(std::string_view data)
{
    std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> bytes{};
    CC_SHA256(data.data(), static_cast<CC_LONG>(data.size()), bytes.data());
    std::ostringstream out;
    for (unsigned byte : bytes) out << std::hex << std::setw(2) << std::setfill('0') << byte;
    return out.str();
}
std::string framed(std::string_view data)
{
    return digest(data) + "\n" + std::string(data);
}
std::string_view verified(std::string_view data)
{
    constexpr auto end = 2 * CC_SHA256_DIGEST_LENGTH;
    if (data.size() <= end || data[end] != '\n' || digest(data.substr(end + 1)) != data.substr(0, end))
        throw std::runtime_error("invalid state checksum");
    return data.substr(end + 1);
}

[[noreturn]] void failure(const fs::path& path)
{
    throw std::system_error(errno, std::generic_category(), path.string());
}
void regular(int fd, const fs::path& path)
{
    struct stat info{};
    if (fstat(fd, &info)) failure(path);
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1
        || (info.st_mode & 0077))
        throw std::runtime_error("unsafe file " + path.string());
}
Fd open_file(const fs::path& path, int flags, mode_t mode = 0600)
{
    Fd fd(open(path.c_str(), flags | regular_flags, mode));
    if (!fd) failure(path);
    regular(fd.value, path);
    return fd;
}
void put(int fd, std::string_view data, const fs::path& path)
{
#ifdef LSCHED_TESTING
    if (const char* full = std::getenv("LSCHED_TEST_FULL"); full && path.filename() == full) {
        errno = ENOSPC;
        failure(path);
    }
#endif
    while (!data.empty()) {
        const auto n = write(fd, data.data(), data.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) failure(path);
        data.remove_prefix(static_cast<std::size_t>(n));
    }
    if (fsync(fd)) failure(path);
}
void sync_dir(const fs::path& path)
{
    Fd fd(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!fd || fsync(fd.value)) failure(path);
}
void replace(const fs::path& path, std::string_view data)
{
    const auto temp = path.parent_path() / ("." + path.filename().string() + ".tmp");
    auto fd = open_file(temp, O_WRONLY | O_CREAT | O_TRUNC);
    put(fd.value, data, path);
    if (rename(temp.c_str(), path.c_str())) failure(path);
    sync_dir(path.parent_path());
}
void directory(const fs::path& path)
{
    if (mkdir(path.c_str(), 0700) && errno != EEXIST) failure(path);
    struct stat info{};
    if (lstat(path.c_str(), &info)) failure(path);
    if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 0077))
        throw std::runtime_error("unsafe state directory " + path.string());
}
bool present(const fs::path& path)
{
    struct stat sb{};
    if (!lstat(path.c_str(), &sb)) return true;
    if (errno != ENOENT) failure(path);
    return false;
}
Id number(std::string_view str)
{
    Id id = 0;
    const auto [end, err] = std::from_chars(str.data(), str.data() + str.size(), id);
    if (err != std::errc{} || end != str.data() + str.size() || !id
        || str != std::to_string(id)) throw std::runtime_error("invalid state ID");
    return id;
}
bool valid_path(const Change& change)
{
    const fs::path p(change.path);
    if (p.empty() || p.is_absolute() || p.lexically_normal() != p) return false;
    const auto part = [&](std::size_t index) {
        auto it = p.begin();
        for (std::size_t i = 0; i < index && it != p.end(); ++i) ++it;
        return it != p.end() ? it->string() : std::string();
    };
    const auto tree = part(0);
    if (change.kind == Change::append)
        return tree == "history" && p.extension() == ".tsv" && part(2).empty();
    if (change.kind == Change::write) {
        if (change.path == "drain") return true;
        if (tree != "live" && tree != "waiting") return false;
        number(part(1));
        return part(2) == "record" && part(3).empty();
    }
    const auto id = number(part(1));
    if (!part(2).empty()) return false;
    if (tree == "stage")
        return change.data == key("waiting", id) || change.data == key("live", id);
    return (tree == "waiting" || tree == "live")
        && change.data == key(tree == "waiting" ? "retired/wait" : "retired/job", id);
}
void end(std::istream& in)
{
    if (!in || (in >> std::ws, !in.eof())) throw std::runtime_error("malformed state");
}
}

Fd::Fd(Fd&& other) noexcept : value(other.value) { other.value = -1; }
Fd& Fd::operator=(Fd&& other) noexcept
{
    if (this != &other) {
        close();
        value = other.value;
        other.value = -1;
    }
    return *this;
}
Fd::~Fd() { close(); }
void Fd::close()
{
    if (value >= 0) ::close(value);
    value = -1;
}

std::string read_file(const fs::path& path)
{
    auto fd = open_file(path, O_RDONLY);
    std::string result;
    std::array<char, 4096> buffer{};
    for (;;) {
        const auto n = read(fd.value, buffer.data(), buffer.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) failure(path);
        if (!n) return result;
        result.append(buffer.data(), static_cast<std::size_t>(n));
        if (result.size() > max_record) throw std::runtime_error("state file too large " + path.string());
    }
}

std::string unique_nonce()
{
    std::array<unsigned char, 16> buffer{};
    arc4random_buf(buffer.data(), buffer.size());
    std::ostringstream out;
    for (unsigned byte : buffer) out << std::hex << std::setw(2) << std::setfill('0') << byte;
    return out.str();
}

std::string boot_id()
{
#ifdef LSCHED_TESTING
    if (const char* boot = std::getenv("LSCHED_TEST_BOOT")) return boot;
#endif
    char uuid[64]{};
    size_t size = sizeof(uuid);
    if (sysctlbyname("kern.bootsessionuuid", uuid, &size, nullptr, 0) || !size || size > sizeof(uuid))
        return {};
    return std::string(uuid, strnlen(uuid, size));
}

Tick now()
{
    Tick t = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
#ifdef LSCHED_TESTING
    if (const char* delta = std::getenv("LSCHED_TEST_TICK")) t += std::atoll(delta);
#endif
    return t;
}

std::string utc()
{
    auto stamp = std::time(nullptr);
#ifdef LSCHED_TESTING
    if (const char* delta = std::getenv("LSCHED_TEST_WALL")) stamp += std::atoll(delta);
#endif
    std::tm date{};
    char text[24]{};
    if (!gmtime_r(&stamp, &date) || !strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &date))
        throw std::runtime_error("unrepresentable wall clock");
    return text;
}

std::string key(std::string_view tree, Id id)
{
    return std::string(tree) + "/" + std::to_string(id);
}
Fd token(const fs::path& path, int mode)
{
    auto fd = open_file(path, O_RDONLY);
    if (!flock(fd.value, mode | LOCK_NB)) return fd;
    if (errno != EWOULDBLOCK) failure(path);
    return Fd{};
}

#ifdef LSCHED_TESTING
void fault(std::string_view name, const fs::path& root)
{
    const char* point = std::getenv("LSCHED_TEST_POINT");
    if (!point || name != point) return;
    const auto marker = root / ("hit-" + std::string(name));
    const auto resume = root / ("go-" + std::string(name));
    if (access(resume.c_str(), F_OK) == 0) return;
    Fd fd(open(marker.c_str(), O_CLOEXEC | O_CREAT | O_EXCL | O_WRONLY, 0600));
    if (!fd) return;
    dprintf(fd.value, "%d\n", getpid());
    fd.close();
    while (access(resume.c_str(), F_OK) && errno == ENOENT)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
}
#endif

bool safe_label(std::string_view s)
{
    return !s.empty() && s.size() <= 80 && std::ranges::all_of(s, [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
            || c == '.' || c == '-' || c == '_';
    });
}

std::string serialize(const Record& r)
{
    // Old readers preserve the opaque command string. For an admitted
    // exclusive job they see a full CPU reservation and cannot admit peers.
    const auto command = r.wire_cpu || r.request.exclusive
        ? "@exclusive " + std::to_string(r.request.cpu) + " " + r.command : r.command;
    std::ostringstream out;
    out << (r.parent || !r.children.empty() ? "2 " : "1 ") << r.id << ' ' << static_cast<int>(r.state) << ' ' << static_cast<int>(r.gate)
        << ' ' << static_cast<int>(r.request.kind) << ' ' << r.request.bytes << ' ' << (r.wire_cpu ? r.wire_cpu : r.request.cpu)
        << ' ' << r.request.limit << ' ' << r.request.estimate << ' ' << static_cast<int>(r.coverage)
        << ' ' << r.uid << ' ' << r.created << ' ' << r.heartbeat << ' ' << r.ticket
        << ' ' << r.deadline << ' ' << r.age << ' ' << r.revision << ' ' << r.eligible;
    out << ' ' << std::quoted(r.nonce) << ' ' << std::quoted(r.boot) << ' ' << std::quoted(r.lane)
        << ' ' << std::quoted(r.label) << ' ' << std::quoted(command)
        << ' ' << std::quoted(r.note) << ' ' << std::quoted(r.hold);
    const auto identity = [&](const Identity& p) { out << ' ' << p.pid << ' ' << p.sec << ' ' << p.usec; };
    for (const auto& p : {r.front, r.guard, r.launcher}) identity(p);
    out << ' ' << r.roster.size();
    for (const auto& p : r.roster) identity(p);
    if (r.parent || !r.children.empty()) {
        out << ' ' << r.parent << ' ' << r.children.size();
        for (const auto child : r.children) out << ' ' << child;
    }
    return framed(out.str() + "\n");
}

Record parse_record(const std::string& data)
{
    std::istringstream in{std::string(verified(data))};
    int version = 0, state = -1, gate = -1, kind = -1, coverage = -1;
    Record r;
    in >> version >> r.id >> state >> gate >> kind >> r.request.bytes >> r.request.cpu
       >> r.request.limit >> r.request.estimate >> coverage >> r.uid
       >> r.created >> r.heartbeat >> r.ticket >> r.deadline >> r.age >> r.revision >> r.eligible;
    for (auto* value : {&r.nonce, &r.boot, &r.lane, &r.label, &r.command, &r.note, &r.hold})
        in >> std::quoted(*value);
    if (r.command.starts_with("@exclusive ")) {
        const auto delimiter = r.command.find(' ', 11);
        if (delimiter == std::string::npos) throw std::runtime_error("invalid exclusive request");
        const auto declared = number(std::string_view(r.command).substr(11, delimiter - 11));
        if (declared > r.request.cpu) throw std::runtime_error("invalid exclusive CPU declaration");
        if (declared != r.request.cpu) r.wire_cpu = r.request.cpu;
        r.request.cpu = static_cast<unsigned>(declared);
        r.request.exclusive = true;
        r.command.erase(0, delimiter + 1);
    }
    const auto identity = [&](Identity& p) {
        in >> p.pid >> p.sec >> p.usec;
        if (p.pid < 0 || p.usec >= 1'000'000) throw std::runtime_error("invalid process identity");
    };
    for (auto* p : {&r.front, &r.guard, &r.launcher}) identity(*p);
    std::size_t size = 0;
    in >> size;
    if (size > 65'536) throw std::runtime_error("invalid roster size");
    r.roster.resize(size);
    for (auto& p : r.roster) identity(p);
    if (version == 2) {
        in >> r.parent >> size;
        if (!in || size > 12 || r.parent >= r.id) throw std::runtime_error("invalid nested membership");
        r.children.resize(size);
        Id previous = r.id;
        for (auto& child : r.children) {
            in >> child;
            if (!in || child <= previous) throw std::runtime_error("invalid nested child");
            previous = child;
        }
        if ((!r.parent && r.children.empty()) || state == static_cast<int>(State::waiting)
            || (state == static_cast<int>(State::released) && !r.children.empty()))
            throw std::runtime_error("inconsistent nested membership");
    }
    end(in);
    if ((version != 1 && version != 2) || !r.id || state < 0 || state > static_cast<int>(State::released)
        || gate < 0 || gate > static_cast<int>(Gate::closed) || kind < 0 || kind > 2
        || coverage < 0 || coverage > static_cast<int>(Coverage::strict)
        || r.uid != geteuid() || r.nonce.size() != 32 || !safe_label(r.nonce)
        || !safe_label(r.boot) || !safe_label(r.lane) || !safe_label(r.label)
        || r.created <= 0 || r.heartbeat <= 0 || r.ticket < 0 || r.deadline < 0
        || r.request.limit < 0 || r.request.estimate < 0)
        throw std::runtime_error("invalid record");
    r.state = static_cast<State>(state);
    r.gate = static_cast<Gate>(gate);
    r.request.kind = static_cast<Class>(kind);
    r.coverage = static_cast<Coverage>(coverage);
    r.request.enforceable = r.coverage == Coverage::leaf;
    if ((r.state == State::waiting && r.gate != Gate::sealed)
        || (r.state == State::running && (r.gate == Gate::sealed || !r.guard.pid || !r.launcher.pid))
        || ((r.state == State::released || r.state == State::accounted || r.state == State::uncertain)
            && (r.gate != Gate::closed || r.note.empty())))
        throw std::runtime_error("inconsistent reservation lifecycle");
    return r;
}

Store::Store(const fs::path& deployment) : boot(boot_id())
{
    const char* configured = std::getenv("LSCHED_ROOT");
    const char* home = std::getenv("HOME");
    if (deployment.empty() && (!configured || !*configured) && (!home || !*home))
        throw std::runtime_error("set LSCHED_ROOT or HOME");
    if (boot.empty()) throw std::runtime_error("boot identity unavailable");
    root = deployment.empty()
        ? fs::absolute(configured && *configured ? fs::path(configured) : fs::path(home) / ".lsched")
        : deployment;
    directory(root);
    root = fs::canonical(root);
    const auto lease = lock();
    for (const auto name : {"waiting", "live", "history", "stage", "retired", "retired/wait", "retired/job"})
        directory(root / name);
    if (!present(root / "config")) {
        if (!present(root / "sequence")) {
            if (!ids("live").empty() || !ids("waiting").empty() || !fs::is_empty(root / "history")
                || present(root / "pending")) throw std::runtime_error("missing sequence");
            replace(root / "sequence", framed("1"));
        }
        replace(root / "config", "1 17179869184 12 1 6442450944 4 30 6000000000\n");
    }
    std::istringstream in(read_file(root / "config"));
    unsigned version = 0;
    in >> version >> config.bytes >> config.cpu >> config.timing >> config.large
       >> config.timing_age >> config.job_age >> config.teardown;
    end(in);
    if (version != 1 || !config.bytes || config.bytes > 16 * gib || !config.cpu || config.cpu > 12
        || config.timing != 1 || config.large != 6 * gib || config.timing_age != 4
        || config.job_age != 30 || config.teardown != 6 * second)
        throw std::runtime_error("invalid configuration");
    number(verified(read_file(root / "sequence")));
}

Fd Store::lock()
{
    auto fd = open_file(root / "lock", O_RDWR | O_CREAT);
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (flock(fd.value, LOCK_EX | LOCK_NB)) {
        if (errno != EWOULDBLOCK && errno != EINTR) failure(root / "lock");
        if (std::chrono::steady_clock::now() >= until) throw std::runtime_error("HOLD transaction-lock");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    fault("transaction", root);
    replay();
    clean();
    return fd;
}

void Store::commit(const std::vector<Change>& changes)
{
    if (changes.empty()) return;
    std::ostringstream out;
    out << changes.size() << '\n';
    for (const auto& c : changes) {
        if (!valid_path(c)) throw std::runtime_error("invalid state operation");
        out << static_cast<int>(c.kind) << ' ' << std::quoted(c.path) << ' ' << std::quoted(c.data) << '\n';
    }
    const auto data = framed(out.str());
    if (data.size() > max_record) throw std::runtime_error("transaction too large");
    replace(root / "pending", data);
    replay();
}

void Store::replay()
{
    if (!present(root / "pending")) return;
    const auto data = read_file(root / "pending");
    std::istringstream in{std::string(verified(data))};
    std::size_t count = 0;
    in >> count;
    if (!count || count > 100'000) throw std::runtime_error("invalid pending transaction");
    std::vector<Change> changes(count);
    for (auto& c : changes) {
        int kind = -1;
        in >> kind >> std::quoted(c.path) >> std::quoted(c.data);
        if (!in || kind < 0 || kind > 2) throw std::runtime_error("invalid pending transaction");
        c.kind = static_cast<Change::Kind>(kind);
        if (!valid_path(c)) throw std::runtime_error("invalid pending operation");
    }
    end(in);
    fault("journal", root);
    for (const auto& c : changes) {
        const auto path = root / c.path;
        if (c.kind == Change::write) {
            replace(path, c.data);
        } else if (c.kind == Change::append) {
            auto fd = open_file(path, O_WRONLY | O_CREAT | O_APPEND);
            put(fd.value, "\n" + c.data, path);
            sync_dir(path.parent_path());
            fault("history-appended", root);
#ifdef LSCHED_TESTING
            if (c.data.find("\tEND\t") != std::string::npos) fault("terminal-history", root);
            if (c.data.find("\tORPHAN\t") != std::string::npos) fault("orphan-history", root);
            if (c.data.find("\tTICKET\t") != std::string::npos) fault("ticket-history", root);
            if (c.data.find("\tREATTACH\t") != std::string::npos) fault("reattach-history", root);
#endif
        } else {
            const auto dest = root / c.data;
            if (present(path)) {
                if (present(dest) || rename(path.c_str(), dest.c_str())) throw std::runtime_error("state publication failed");
            } else if (!present(dest)) throw std::runtime_error("missing state publication");
            sync_dir(dest.parent_path());
            sync_dir(path.parent_path());
            fault("moved", root);
        }
    }
    if (unlink((root / "pending").c_str())) failure(root / "pending");
    sync_dir(root);
}

void Store::clean()
{
    for (const auto tree : {"stage", "retired/wait", "retired/job"}) {
        const auto path = root / tree;
        if (!present(path)) continue;
        for (const auto& entry : fs::directory_iterator(path)) fs::remove_all(entry.path());
    }
}

Id Store::allocate()
{
    const Id id = number(verified(read_file(root / "sequence")));
    if (id == std::numeric_limits<Id>::max()) throw std::runtime_error("sequence exhausted");
    replace(root / "sequence", framed(std::to_string(id + 1)));
    return id;
}
Fd Store::stage(Id id, const Record& r, int mode)
{
    const auto path = root / key("stage", id);
    directory(path);
    auto fd = open_file(path / "token", O_RDWR | O_CREAT | O_EXCL);
    if (flock(fd.value, mode | LOCK_NB)) failure(path / "token");
    put(fd.value, {}, path / "token");
    replace(path / "record", serialize(r));
    sync_dir(path.parent_path());
    return fd;
}
Record Store::read(std::string_view tree, Id id) const
{
    auto r = parse_record(read_file(root / key(tree, id) / "record"));
    if (r.id != id || ((tree == "waiting") != (r.state == State::waiting)) || !valid(config, r.request))
        throw std::runtime_error("record identity or request mismatch");
    return r;
}
std::vector<Id> Store::ids(std::string_view tree) const
{
    std::vector<Id> items;
    for (const auto& entry : fs::directory_iterator(root / tree)) {
        if (!fs::is_directory(entry.symlink_status())) throw std::runtime_error("invalid state directory entry");
        items.push_back(number(entry.path().filename().string()));
    }
    std::ranges::sort(items);
    return items;
}
void Store::discard_stage(Id id) const { fs::remove_all(root / key("stage", id)); }

Change update(std::string_view tree, const Record& r)
{
    return {Change::write, key(tree, r.id) + "/record", serialize(r)};
}
Change relocate(std::string_view from, std::string_view to, Id id)
{
    return {Change::move, key(from, id), key(to, id)};
}
}
