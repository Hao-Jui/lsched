#include "accounting.hpp"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>

namespace lsched {
namespace {
std::string field(std::string_view value)
{
    std::string result;
    for (const auto c : value) {
        switch (c) {
        case '\\': result += "\\\\"; break;
        case '\t': result += "\\t"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        default: result += c; break;
        }
    }
    return result;
}
}

Change event(const Record& r, std::string_view type, std::string_view detail)
{
    const auto stamp = utc();
    std::ostringstream row;
    row << r.id << '-' << r.revision << '-' << type << '\t' << stamp << '\t' << r.boot
        << '\t' << now() << '\t' << type << '\t' << r.id << '\t' << r.lane << '\t' << r.label
        << '\t' << name(r.request.kind) << '\t' << r.request.cpu << '\t' << r.request.bytes
        << '\t' << field(detail);
    if (r.parent) row << " parent=" << r.parent;
    const auto data = row.str();
    return {Change::append, "history/" + stamp.substr(0, 7) + ".tsv",
            std::to_string(data.size()) + '\t' + data + '\n'};
}

std::string cpu_cores(std::optional<double> cores)
{
    if (!cores) return "-";
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << *cores;
    return out.str();
}

std::string totals_text(const Config& cfg, const std::vector<Record>& records, Id except)
{
    Totals totals;
    for (const auto& r : records)
        if (!r.parent && r.id != except && charged(r.state)) add(totals, cfg, r.request);
    std::ostringstream out;
    out << "booked_cpu=" << totals.cpu << " booked_GiB=" << std::setprecision(6)
        << static_cast<double>(totals.bytes) / gib << " jobs=" << totals.jobs
        << " timing=" << totals.timing << " baseline=" << totals.baseline;
    return out.str();
}

void history(Store& store, std::ostream& out)
{
    std::vector<fs::path> paths;
    {
        const auto lease = store.lock();
        for (const auto& entry : fs::directory_iterator(store.root / "history"))
            if (entry.is_regular_file() && entry.path().extension() == ".tsv") paths.push_back(entry.path());
    }
    std::ranges::sort(paths);
    struct Row {
        std::string text, boot, type, lane, detail;
        Tick when = 0;
        Id id = 0;
    };
    std::set<std::string> seen;
    std::vector<Row> rows;
    for (const auto& path : paths) {
        std::ifstream in(path);
        for (std::string line; std::getline(in, line);) {
            const auto tab = line.find('\t');
            if (tab == std::string::npos || std::to_string(line.size() - tab - 1) != line.substr(0, tab)) continue;
            Row r;
            r.text = line.substr(tab + 1);
            std::istringstream fields(r.text);
            std::string event_id, stamp, ignored;
            fields >> event_id >> stamp >> r.boot >> r.when >> r.type >> r.id >> r.lane;
            for (int i = 0; i < 4; ++i) fields >> ignored;
            if (!fields || !seen.insert(event_id).second) continue;
            if (fields.peek() == '\t') fields.get();
            std::getline(fields, r.detail);
            rows.push_back(std::move(r));
        }
    }
    std::map<Id, Row> waiting;
    std::map<std::pair<std::string,std::string>, Tick> totals;
    for (const auto& r : rows) out << r.text << '\n';
    std::ranges::stable_sort(rows, {}, [](const Row& r) { return std::pair{r.boot, r.when}; });
    for (const auto& r : rows) {
        if (r.type != "ENQ" && r.type != "REATTACH" && r.type != "HOLD"
            && r.type != "TICKET" && r.type != "ADMIT" && r.type != "CANCEL") continue;
        const auto it = waiting.find(r.id);
        if (it != waiting.end() && it->second.boot == r.boot) {
            const auto& earlier = it->second;
            totals[{earlier.lane, earlier.detail}] += std::max<Tick>(0, r.when - earlier.when);
        }
        if (r.type == "ADMIT" || r.type == "TICKET" || r.type == "CANCEL") waiting.erase(r.id);
        else waiting[r.id] = r;
    }
    for (const auto& [group, duration] : totals)
        out << "WAIT\t" << group.first << '\t' << group.second << '\t'
            << static_cast<double>(duration) / (60 * second) << " min\n";
}
}
