// Simulates several people editing the same few objects at once over a slow, uneven
// connection, and checks that every screen ends up identical to the server.
// Build and run:  c++ -std=c++20 -Isrc tests/sync_test.cpp -o sync_test && ./sync_test
#include "SyncCore.hpp"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
using namespace lt;

struct Event { int from; long long n; std::vector<Op> ops; };
struct Client { SyncCore core; std::optional<Batch> posting; size_t seen = 0; std::map<std::string, std::string> screen; };

#define CHECK(x) do { if (!(x)) { std::printf("FAILED: %s (line %d)\n", #x, __LINE__); std::exit(1); } } while (0)

int main() {
    for (unsigned seed = 0; seed < 5000; seed++) {
        std::mt19937 rng(seed);
        auto roll = [&](int n) { return int(rng() % n); };
        std::vector<Event> log;
        std::map<std::string, std::string> server;
        std::map<int, long long> acked;
        std::vector<Client> clients(2 + roll(3));

        auto edit = [&](Client& c, int id) {
            auto key = "o" + std::to_string(roll(6));
            if (roll(3) == 0) {
                if (!c.screen.contains(key)) return;
                c.screen.erase(key);
                c.core.localEdit(key, std::nullopt);
            } else {
                auto v = std::to_string(id) + ":" + std::to_string(rng());
                c.screen[key] = v;
                c.core.localEdit(key, v);
            }
        };
        auto step = [&](Client& c, int id, int what) {
            if (what == 0 && !c.posting && c.core.hasOutgoing()) c.posting = c.core.takeBatch(1 + roll(4), 1 << 20);
            if (what == 1 && c.posting) { // reaches the server
                if (c.posting->n > acked[id]) {
                    for (auto& [k, v] : c.posting->ops) { if (v) server[k] = *v; else server.erase(k); }
                    log.push_back({ id, c.posting->n, c.posting->ops });
                    acked[id] = c.posting->n;
                }
                if (roll(4)) c.posting.reset(); // else: the reply got lost and it is sent again
            }
            if (what == 2 && c.seen < log.size()) {
                auto& e = log[c.seen++];
                if (e.from == id) c.core.receipt(e.n);
                else for (auto& [k, v] : e.ops) if (c.core.remoteEdit(k, v)) { if (v) c.screen[k] = *v; else c.screen.erase(k); }
            }
            if (what == 3) { // fell too far behind: gets a full copy
                std::vector<Op> snap(server.begin(), server.end());
                for (auto& [k, v] : c.core.diffAgainst(snap, acked[id])) {
                    CHECK(c.core.remoteEdit(k, v));
                    if (v) c.screen[k] = *v; else c.screen.erase(k);
                }
                c.seen = log.size();
            }
        };
        for (int i = 0; i < 300; i++) {
            int id = roll(int(clients.size()));
            if (roll(3) == 0) edit(clients[id], id);
            else step(clients[id], id, roll(40) == 0 ? 3 : roll(3));
        }
        for (int i = 0; i < 2000; i++) for (int id = 0; id < int(clients.size()); id++) step(clients[id], id, i % 3);
        for (auto& c : clients) {
            CHECK(!c.core.hasOutgoing() && !c.posting);
            CHECK(c.screen == server);
            CHECK((std::map<std::string, std::string>(c.core.items().begin(), c.core.items().end()) == server));
        }
    }

    auto o = splitObject("1,899,2,-15.5,3,45,57,1.2");
    CHECK(o.x == "-15.5" && o.y == "45" && o.rest == "1,899,57,1.2,");
    auto s = splitSettings("kS38,1_40_2_125_3_255_11_255_12_255_13_255_4_-1_6_1000_7_1|1_0_6_5|,kA13,0,kA14,,kA6,3,kS39,2");
    CHECK(s.size() == 5 && s["c:5"] == "1_0_6_5" && s["h:kA14"].empty() && s["h:kA6"] == "3");
    CHECK(splitSettings(joinSettings(s)) == s);
    CHECK(isSetting("h:kA6") && isSetting("c:5") && !isSetting("u1.4") && !isSetting("u12.4"));
    std::puts("sync: all checks passed");
}
