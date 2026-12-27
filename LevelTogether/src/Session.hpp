#pragma once
#include "SyncCore.hpp"
#include <Geode/Geode.hpp>
#include <Geode/utils/web.hpp>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace lt {

constexpr int PROTOCOL = 1;

// What the server hands back when a room is created or joined.
struct RoomInfo {
    std::string server, code, token, id;
    long long seq = 0, presence = 0;
    std::vector<Op> items;
    bool host = false;

    static geode::Result<RoomInfo> parse(matjson::Value const& json, std::string server, bool host);
};

std::vector<Op> parseOps(matjson::Value const& json);
std::string errorText(geode::utils::web::WebResponse const& response);

struct Peer {
    std::string name;
    cocos2d::CCPoint target;
    cocos2d::CCNode* node = nullptr;
};

// One live collab. It is a child of the editor layer, so it runs every frame while
// the editor is open and goes away together with it.
class Session : public cocos2d::CCNode {
public:
    static Session* get() { return s_active; }
    static Session* start(LevelEditorLayer* layer, RoomInfo info);
    // Creates a local copy of the room's level and opens it in the editor.
    static void openJoined(RoomInfo info);

    ~Session() override;
    void update(float dt) override;

    std::string const& code() const { return m_room.code; }
    std::map<std::string, Peer> const& peers() const { return m_peers; }
    bool connected() const { return m_connected; }
    bool loading() const { return m_loading; }
    size_t waiting() const { return m_incoming.size(); }
    void jumpTo(std::string const& peerId);
    void end(std::string const& reason, bool isError);

private:
    struct Tracked {
        geode::Ref<GameObject> object;
        std::string key;
        size_t hash = 0;
        unsigned stamp = 0;
    };
    struct Incoming {
        enum Kind { Edits, Receipt, Snapshot } kind = Edits;
        std::vector<Op> ops;
        long long n = 0;
        size_t next = 0;
    };
    using Clock = std::chrono::steady_clock;

    bool init(LevelEditorLayer* layer, RoomInfo info);

    // local editor -> shared items
    std::string save(GameObject* object);
    Tracked& track(GameObject* object, std::string key, std::string const& saved);
    bool scanObjects(Clock::time_point deadline);
    void scanValues(Clock::time_point deadline);
    void checkValue(Tracked& tracked);
    std::unordered_map<std::string, std::string> readSettings();
    void scanSettings();

    // shared items -> local editor
    void applyIncoming(Clock::time_point deadline);
    void applyObject(std::string const& key, Value const& value);
    void applySettings(std::vector<Op> const& ops);
    bool moveInPlace(Tracked& tracked, std::string const& current, std::string const& wanted);
    GameObject* spawn(std::string const& saved);
    void removeTracked(std::string const& key);
    void forgetUndo();

    // network
    geode::utils::web::WebRequest request() const;
    void poll();
    void onPoll(geode::utils::web::WebResponse response);
    void push();
    void onPush(geode::utils::web::WebResponse response);
    void setConnected(bool connected);
    void setPeers(matjson::Value const& json);
    void updatePeers(float dt);

    static Session* s_active;

    LevelEditorLayer* m_layer = nullptr;
    RoomInfo m_room;
    SyncCore m_core;
    bool m_ended = false;
    bool m_connected = true;
    bool m_loading = false;

    std::unordered_map<std::string, Tracked> m_tracked;       // by key; nodes never move
    std::unordered_map<GameObject*, Tracked*> m_byObject;
    std::unordered_map<std::string, std::string> m_settings;  // last seen in this editor
    // Removed objects stay alive for the session: undo history and open popups can
    // still be pointing at them.
    std::vector<geode::Ref<GameObject>> m_removed;
    std::unordered_set<GameObject*> m_removedNow;
    long long m_nextObject = 0;
    unsigned m_stamp = 0;
    unsigned m_scanIndex = 0, m_selectedIndex = 0;
    float m_scanTimer = 0, m_settingsTimer = 0, m_settle = 0;

    std::deque<Incoming> m_incoming;
    geode::async::TaskHolder<geode::utils::web::WebResponse> m_pollTask, m_pushTask;
    std::optional<Batch> m_batch;
    float m_pollWait = 0, m_pushWait = 0;
    cocos2d::CCPoint m_sentCursor;
    float m_cursorTimer = 0;

    std::map<std::string, Peer> m_peers;
    bool m_peersKnown = false;
};

} // namespace lt
