#pragma once
// The conflict rules, kept free of any Geometry Dash code so they can be tested alone
// (see tests/sync_test.cpp).
//
// The level is a set of key -> string items. The server puts everyone's edits into one
// numbered order and the last edit to an item wins. A client applies other people's
// edits in that order, except to an item it has an edit of its own on the way for:
// that edit is ordered later, so it wins on every other screen too.

#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lt {

using Value = std::optional<std::string>; // nullopt means "deleted"
using Op = std::pair<std::string, Value>;

struct Batch {
    long long n = 0;
    std::vector<Op> ops;
};

class SyncCore {
public:
    // What this client believes each item is, counting its own unsent edits.
    std::unordered_map<std::string, std::string> const& items() const { return m_items; }

    std::string const* find(std::string const& key) const {
        auto it = m_items.find(key);
        return it == m_items.end() ? nullptr : &it->second;
    }

    // The local player changed something.
    void localEdit(std::string const& key, Value value) {
        if (value) m_items[key] = *value;
        else m_items.erase(key);
        auto [it, isNew] = m_outgoing.insert_or_assign(key, std::move(value));
        if (isNew) m_order.push_back(key);
    }

    bool hasOutgoing() const { return !m_outgoing.empty(); }

    // Moves unsent edits into a batch. Only one batch may be on its way at a time.
    Batch takeBatch(size_t maxOps, size_t maxBytes) {
        Batch batch;
        batch.n = ++m_lastBatch;
        size_t bytes = 0;
        while (!m_order.empty() && batch.ops.size() < maxOps && bytes < maxBytes) {
            auto key = std::move(m_order.front());
            m_order.pop_front();
            auto node = m_outgoing.extract(key);
            bytes += key.size() + (node.mapped() ? node.mapped()->size() : 0);
            m_inflight[key] = batch.n;
            batch.ops.emplace_back(std::move(key), std::move(node.mapped()));
        }
        return batch;
    }

    // The server's receipt for one of our batches, at its place in the shared order.
    void receipt(long long n) {
        std::erase_if(m_inflight, [n](auto const& p) { return p.second <= n; });
    }

    // Whether we have an edit of our own that will be ordered after what we're reading.
    bool isOurs(std::string const& key) const {
        return m_outgoing.contains(key) || m_inflight.contains(key);
    }

    // Records someone else's edit. Returns false if it must not be applied.
    bool remoteEdit(std::string const& key, Value const& value) {
        if (isOurs(key)) return false;
        if (value) m_items[key] = *value;
        else m_items.erase(key);
        return true;
    }

    // Given a full copy of the room, lists the edits that bring us in line with it.
    std::vector<Op> diffAgainst(std::vector<Op> const& snapshot, long long ack) {
        this->receipt(ack);
        std::vector<Op> out;
        std::unordered_set<std::string> present;
        for (auto const& [key, value] : snapshot) {
            if (!value) continue;
            present.insert(key);
            auto mine = this->find(key);
            if (!isOurs(key) && (!mine || *mine != *value)) out.emplace_back(key, value);
        }
        for (auto const& [key, _] : m_items) {
            if (!present.contains(key) && !isOurs(key)) out.emplace_back(key, std::nullopt);
        }
        return out;
    }

private:
    std::unordered_map<std::string, std::string> m_items;
    std::unordered_map<std::string, Value> m_outgoing;
    std::deque<std::string> m_order;
    std::unordered_map<std::string, long long> m_inflight;
    long long m_lastBatch = 0;
};

// Splits "a,b,c" style strings. Empty fields are kept.
inline std::vector<std::string> split(std::string const& s, char sep) {
    std::vector<std::string> out;
    size_t start = 0;
    while (true) {
        auto end = s.find(sep, start);
        out.push_back(s.substr(start, end - start));
        if (end == std::string::npos) return out;
        start = end + 1;
    }
}

struct ObjectString {
    std::string x, y, rest; // rest: the string without its position
};

// Object strings are "1,<id>,2,<x>,3,<y>,...".
inline ObjectString splitObject(std::string const& s) {
    ObjectString out;
    auto parts = split(s, ',');
    for (size_t i = 0; i + 1 < parts.size(); i += 2) {
        if (parts[i] == "2") out.x = parts[i + 1];
        else if (parts[i] == "3") out.y = parts[i + 1];
        else out.rest += parts[i] + "," + parts[i + 1] + ",";
    }
    return out;
}

// Level settings are "key,value,key,value"; kS38 holds every color channel, joined by "|".
// Each setting and each color becomes its own item, so two people can edit different ones.
inline std::unordered_map<std::string, std::string> splitSettings(std::string const& header) {
    std::unordered_map<std::string, std::string> out;
    auto parts = split(header, ',');
    for (size_t i = 0; i + 1 < parts.size(); i += 2) {
        auto const& key = parts[i];
        // colour page and the next-free-ID counter belong to each player's own editor
        if (key.empty() || key == "kS39" || key == "kA47") continue;
        if (key != "kS38") {
            out["h:" + key] = parts[i + 1];
            continue;
        }
        for (auto const& color : split(parts[i + 1], '|')) {
            auto fields = split(color, '_');
            for (size_t j = 0; j + 1 < fields.size(); j += 2) {
                if (fields[j] == "6") {
                    out["c:" + fields[j + 1]] = color;
                    break;
                }
            }
        }
    }
    return out;
}

inline bool isSetting(std::string const& key) {
    return key.size() > 1 && key[1] == ':';
}

// The reverse of splitSettings.
template <class Map>
std::string joinSettings(Map const& items) {
    std::string colors, rest;
    for (auto const& [key, value] : items) {
        if (key.starts_with("c:")) colors += value + "|";
        else if (key.starts_with("h:")) rest += "," + key.substr(2) + "," + value;
    }
    return "kS38," + colors + rest;
}

} // namespace lt
