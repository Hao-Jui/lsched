#pragma once

#include "core.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace lsched {
namespace fs = std::filesystem;

struct Fd {
    int value = -1;
    explicit Fd(int fd = -1) : value(fd) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&&) noexcept;
    Fd& operator=(Fd&&) noexcept;
    ~Fd();
    explicit operator bool() const { return value >= 0; }
    void close();
};

struct Identity {
    pid_t pid = 0;
    std::uint64_t sec = 0;
    std::uint64_t usec = 0;
    bool operator==(const Identity&) const = default;
};

enum class Gate { sealed, authorized, closed };
enum class Coverage { unknown, local, leaf, strict };
struct Record {
    Id id = 0, parent = 0;
    std::vector<Id> children;
    State state = State::waiting;
    Gate gate = Gate::sealed;
    Coverage coverage = Coverage::unknown;
    Request request;
    unsigned wire_cpu = 0;
    uid_t uid = 0;
    std::string nonce, boot, lane, label, command, note, hold;
    Tick created = 0, heartbeat = 0, ticket = 0, deadline = 0;
    unsigned age = 0;
    std::uint64_t revision = 0;
    Identity front, guard, launcher;
    std::vector<Identity> roster;
    bool eligible = false;
};

struct Change {
    enum Kind { write, move, append } kind;
    std::string path;
    std::string data;
};

std::string serialize(const Record&);
Record parse_record(const std::string&);
std::string read_file(const fs::path&);
std::string unique_nonce();
std::string boot_id();
Tick now();
std::string utc();
std::string key(std::string_view tree, Id id);
Fd token(const fs::path&, int mode);
#ifdef LSCHED_TESTING
void fault(std::string_view, const fs::path&);
#else
inline void fault(std::string_view, const fs::path&) {}
#endif
bool safe_label(std::string_view);

class Store {
public:
    fs::path root;
    Config config;
    std::string boot;

    explicit Store(const fs::path& deployment = {});
    Fd lock();
    void commit(const std::vector<Change>&);
    Id allocate();
    Fd stage(Id, const Record&, int mode);
    Record read(std::string_view, Id) const;
    std::vector<Id> ids(std::string_view) const;
    void discard_stage(Id) const;

private:
    void replay();
    void clean();
};

Change update(std::string_view, const Record&);
Change relocate(std::string_view, std::string_view, Id);
}
