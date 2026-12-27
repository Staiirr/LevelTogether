#include "Session.hpp"

using namespace geode::prelude;
using namespace std::chrono_literals;

namespace lt {

Session* Session::s_active = nullptr;

// ---------------------------------------------------------------- helpers

std::vector<Op> parseOps(matjson::Value const& json) {
    std::vector<Op> out;
    if (!json.isArray()) return out;
    out.reserve(json.size());
    for (auto const& op : json) {
        if (!op.isArray() || op.size() != 2 || !op[0].isString()) continue;
        Value value;
        if (op[1].isString()) value = op[1].asString().unwrapOrDefault();
        out.emplace_back(op[0].asString().unwrapOrDefault(), std::move(value));
    }
    return out;
}

Result<RoomInfo> RoomInfo::parse(matjson::Value const& json, std::string server, bool host) {
    RoomInfo info;
    info.server = std::move(server);
    info.host = host;
    info.code = json["code"].asString().unwrapOrDefault();
    info.token = json["token"].asString().unwrapOrDefault();
    info.id = json["id"].asString().unwrapOrDefault();
    if (info.code.empty() || info.token.empty() || info.id.empty()) {
        return Err("That address is not a LevelTogether server");
    }
    info.seq = json["seq"].asInt().unwrapOr(0);
    // peers are fetched by the first poll, so ask for them again
    info.presence = 0;
    info.items = parseOps(json["items"]);
    return Ok(std::move(info));
}

std::string errorText(web::WebResponse const& response) {
    if (auto json = response.json()) {
        auto text = json.unwrap()["error"].asString().unwrapOrDefault();
        if (!text.empty()) return text;
    }
    if (response.code() >= 400) return fmt::format("The server answered with error {}", response.code());
    return "Could not reach the server";
}

static size_t hashOf(std::string const& s) {
    return std::hash<std::string>{}(s);
}

static float toFloat(std::string const& s) {
    return utils::numFromString<float>(s).unwrapOr(0.f);
}

// ---------------------------------------------------------------- start and end

Session* Session::start(LevelEditorLayer* layer, RoomInfo info) {
    if (s_active) s_active->end("", false);
    auto ret = new Session();
    if (!ret->init(layer, std::move(info))) {
        delete ret;
        return nullptr;
    }
    ret->autorelease();
    ret->setID("session"_spr);
    layer->addChild(ret);
    s_active = ret;
    ret->scheduleUpdate();
    ret->poll();
    return ret;
}

bool Session::init(LevelEditorLayer* layer, RoomInfo info) {
    if (!CCNode::init()) return false;
    m_layer = layer;
    m_room = std::move(info);

    if (!m_room.host) {
        // The level was opened with the room's settings already in it.
        for (auto const& [key, value] : m_room.items) {
            if (isSetting(key)) m_core.remoteEdit(key, value);
        }
        m_settings = this->readSettings();
        // Objects go through the same path as live edits, a few at a time.
        std::erase_if(m_room.items, [](Op const& op) { return isSetting(op.first); });
        m_loading = true;
        m_incoming.push_back({ Incoming::Edits, std::move(m_room.items) });
        m_room.items.clear();
    }
    return true;
}

void Session::openJoined(RoomInfo info) {
    std::unordered_map<std::string, std::string> settings;
    for (auto const& [key, value] : info.items) {
        if (value && isSetting(key)) settings[key] = *value;
    }

    auto level = GameLevelManager::get()->createNewLevel();
    level->m_levelName = "Collab " + info.code;
    level->m_levelString = ZipUtils::compressString(joinSettings(settings) + ";", false, 0, 11);
    if (auto it = settings.find("m:song"); it != settings.end()) {
        auto parts = split(it->second, ',');
        if (parts.size() == 2) {
            level->m_audioTrack = utils::numFromString<int>(parts[0]).unwrapOr(0);
            level->m_songID = utils::numFromString<int>(parts[1]).unwrapOr(0);
        }
    }

    FMODAudioEngine::sharedEngine()->stopAllMusic(true);
    auto scene = LevelEditorLayer::scene(level, false);
    auto layer = scene->getChildByType<LevelEditorLayer>(0);
    if (!layer) return;
    Session::start(layer, std::move(info));
    CCDirector::get()->replaceScene(CCTransitionFade::create(.5f, scene));
}

void Session::end(std::string const& reason, bool isError) {
    if (m_ended) return;
    m_ended = true;
    if (s_active == this) s_active = nullptr;
    this->unscheduleUpdate();
    m_pollTask.cancel();
    m_pushTask.cancel();
    for (auto& [_, peer] : m_peers) {
        if (peer.node) peer.node->removeFromParent();
    }
    m_peers.clear();
    async::spawn(
        this->request().timeout(asp::Duration::fromSecs(5)).post(m_room.server + "/leave"),
        [](web::WebResponse) {}
    );
    if (!reason.empty()) {
        Notification::create(reason, isError ? NotificationIcon::Error : NotificationIcon::Info, NOTIFICATION_LONG_TIME)->show();
    }
}

Session::~Session() {
    // The editor is being torn down, and the peer markers with it.
    m_peers.clear();
    this->end("", false);
}

// ---------------------------------------------------------------- every frame

void Session::update(float dt) {
    if (m_ended) return;
    m_pollWait -= dt;
    m_pushWait -= dt;
    m_cursorTimer += dt;
    m_scanTimer += dt;
    m_settingsTimer += dt;

    this->updatePeers(dt);
    if (!m_pollTask.isPending() && m_pollWait <= 0) this->poll();

    // Triggers move things around during a playtest. None of that is an edit.
    if (m_layer->m_playbackMode != PlaybackMode::Not) m_settle = .3f;
    else if (m_settle > 0) m_settle -= dt;

    if (m_settle <= 0) {
        auto now = Clock::now();
        if (m_loading) {
            this->applyIncoming(now + 25ms);
            if (m_incoming.empty()) {
                m_loading = false;
                m_layer->m_editorUI->updateSlider();
                Notification::create("Level loaded", NotificationIcon::Success)->show();
            }
        }
        else if (m_scanTimer > .1f || !m_incoming.empty()) {
            // Own edits must be noticed before anyone else's are applied on top.
            if (this->scanObjects(now + 8ms)) {
                if (m_scanTimer > .1f) {
                    m_scanTimer = 0;
                    this->scanValues(Clock::now() + 4ms);
                }
                if (m_settingsTimer > 1.f) {
                    m_settingsTimer = 0;
                    this->scanSettings();
                }
                this->applyIncoming(Clock::now() + (m_incoming.size() > 20 ? 12ms : 6ms));
            }
        }
    }
    this->push();
}

// ---------------------------------------------------------------- local editor -> shared items

std::string Session::save(GameObject* object) {
    return object->getSaveString(m_layer);
}

Session::Tracked& Session::track(GameObject* object, std::string key, std::string const& saved) {
    auto& tracked = m_tracked[key];
    tracked.object = object;
    tracked.key = std::move(key);
    tracked.hash = hashOf(saved);
    tracked.stamp = m_stamp;
    m_byObject[object] = &tracked;
    return tracked;
}

// Finds objects that appeared or vanished. Comparing against the editor's own list catches
// every way of making or removing objects: building, pasting, undo, other mods.
bool Session::scanObjects(Clock::time_point deadline) {
    m_stamp++;
    size_t seen = 0;
    for (auto object : CCArrayExt<GameObject*>(m_layer->m_objects)) {
        if (!object) continue;
        if (auto it = m_byObject.find(object); it != m_byObject.end()) {
            it->second->stamp = m_stamp;
            seen++;
            continue;
        }
        if (Clock::now() > deadline) return false; // a huge paste; the rest comes next frame
        auto saved = this->save(object);
        if (saved.empty()) continue;
        auto key = fmt::format("{}.{}", m_room.id, ++m_nextObject);
        m_core.localEdit(key, saved);
        this->track(object, std::move(key), saved);
        seen++;
    }
    if (seen != m_byObject.size()) {
        for (auto it = m_byObject.begin(); it != m_byObject.end();) {
            if (it->second->stamp == m_stamp) {
                ++it;
                continue;
            }
            auto key = it->second->key;
            m_removed.push_back(it->second->object);
            m_core.localEdit(key, std::nullopt);
            it = m_byObject.erase(it);
            m_tracked.erase(key);
        }
    }
    return true;
}

void Session::checkValue(Tracked& tracked) {
    auto saved = this->save(tracked.object);
    auto hash = hashOf(saved);
    if (hash == tracked.hash) return;
    tracked.hash = hash;
    m_core.localEdit(tracked.key, std::move(saved));
}

// Finds changed objects. Edits happen to selected objects, so those are checked constantly;
// the rest of the level is swept in the background for anything less usual.
void Session::scanValues(Clock::time_point deadline) {
    auto check = [&](CCArray* objects, unsigned& index, Clock::time_point until) {
        auto count = objects ? objects->count() : 0;
        for (unsigned i = 0; i < count && Clock::now() < until; i++) {
            if (index >= count) index = 0;
            auto object = static_cast<GameObject*>(objects->objectAtIndex(index++));
            if (auto it = m_byObject.find(object); it != m_byObject.end()) this->checkValue(*it->second);
        }
    };
    check(m_layer->m_editorUI->getSelectedObjects(), m_selectedIndex, deadline);
    check(m_layer->m_objects, m_scanIndex, Clock::now() + 2ms);
}

std::unordered_map<std::string, std::string> Session::readSettings() {
    auto out = splitSettings(m_layer->m_levelSettings->getSaveString());
    auto level = m_layer->m_level;
    out["m:song"] = fmt::format("{},{}", level->m_audioTrack, level->m_songID);
    return out;
}

void Session::scanSettings() {
    auto now = this->readSettings();
    for (auto const& [key, value] : now) {
        auto it = m_settings.find(key);
        if (it == m_settings.end() || it->second != value) m_core.localEdit(key, value);
    }
    m_settings = std::move(now);
}

// ---------------------------------------------------------------- shared items -> local editor

void Session::applyIncoming(Clock::time_point deadline) {
    while (!m_incoming.empty() && Clock::now() < deadline) {
        auto& event = m_incoming.front();
        if (event.kind == Incoming::Receipt) {
            m_core.receipt(event.n);
            m_incoming.pop_front();
            continue;
        }
        if (event.kind == Incoming::Snapshot) {
            event.ops = m_core.diffAgainst(event.ops, event.n);
            event.kind = Incoming::Edits;
            continue;
        }
        if (event.next == 0) {
            std::vector<Op> settings;
            for (auto const& op : event.ops) {
                if (isSetting(op.first) && op.second) settings.push_back(op);
            }
            if (!settings.empty()) this->applySettings(settings);
        }
        while (event.next < event.ops.size() && Clock::now() < deadline) {
            auto const& [key, value] = event.ops[event.next++];
            if (!isSetting(key)) this->applyObject(key, value);
        }
        if (event.next >= event.ops.size()) m_incoming.pop_front();
    }
    this->forgetUndo();
}

void Session::applyObject(std::string const& key, Value const& value) {
    auto it = m_tracked.find(key);
    std::string current;
    if (it != m_tracked.end()) {
        // Catches an edit made here since the last scan. It is newer, so it wins.
        current = this->save(it->second.object);
        if (hashOf(current) != it->second.hash) {
            it->second.hash = hashOf(current);
            m_core.localEdit(key, current);
        }
    }
    if (!m_core.remoteEdit(key, value)) return;

    if (value && it != m_tracked.end() && this->moveInPlace(it->second, current, *value)) return;
    this->removeTracked(key);
    if (!value) return;
    if (auto object = this->spawn(*value)) {
        // The hash is of our own copy, so small formatting differences aren't taken for edits.
        this->track(object, key, this->save(object));
    }
}

// Dragging is by far the most common edit, and doesn't need the object rebuilt.
bool Session::moveInPlace(Tracked& tracked, std::string const& current, std::string const& wanted) {
    auto from = splitObject(current), to = splitObject(wanted);
    if (from.rest != to.rest) return false;
    CCPoint delta { toFloat(to.x) - toFloat(from.x), toFloat(to.y) - toFloat(from.y) };
    if (delta.x != 0 || delta.y != 0) m_layer->m_editorUI->moveObject(tracked.object, delta);
    auto saved = this->save(tracked.object);
    tracked.hash = hashOf(saved);
    auto now = splitObject(saved);
    return std::abs(toFloat(now.x) - toFloat(to.x)) < .01f && std::abs(toFloat(now.y) - toFloat(to.y)) < .01f;
}

GameObject* Session::spawn(std::string const& saved) {
    if (saved.find(';') != std::string::npos) return nullptr; // must be exactly one object
    auto made = m_layer->createObjectsFromString(saved + ";", true, true);
    if (!made || made->count() == 0) return nullptr;
    return static_cast<GameObject*>(made->objectAtIndex(0));
}

void Session::removeTracked(std::string const& key) {
    auto it = m_tracked.find(key);
    if (it == m_tracked.end()) return;
    Ref<GameObject> object = it->second.object;
    m_byObject.erase(object);
    m_tracked.erase(it);
    m_removed.push_back(object);
    m_removedNow.insert(object);

    auto ui = m_layer->m_editorUI;
    if (object->m_isSelected || ui->m_selectedObject == object) {
        ui->deselectObject(object);
        if (ui->m_selectedObject == object) {
            object->deselectObject();
            ui->m_selectedObject = nullptr;
        }
        ui->deleteObject(object, true); // also closes the rotate and scale handles
        ui->updateButtons();
        ui->updateObjectInfoLabel();
    }
    else {
        m_layer->removeObject(object, true);
    }
}

// Undoing an action on an object that someone else has since replaced would act on
// something no longer in the level, so those undo steps are dropped.
void Session::forgetUndo() {
    if (m_removedNow.empty()) return;
    auto involves = [&](UndoObject* undo) {
        if (undo->m_objectCopy && m_removedNow.contains(undo->m_objectCopy->m_object)) return true;
        if (!undo->m_objects) return false;
        for (auto entry : CCArrayExt<CCObject*>(undo->m_objects)) {
            if (auto copy = typeinfo_cast<GameObjectCopy*>(entry)) {
                if (m_removedNow.contains(copy->m_object)) return true;
            }
            else if (m_removedNow.contains(static_cast<GameObject*>(entry))) return true;
        }
        return false;
    };
    for (auto list : { m_layer->m_undoObjects, m_layer->m_redoObjects }) {
        if (!list) continue;
        for (int i = int(list->count()) - 1; i >= 0; i--) {
            if (involves(static_cast<UndoObject*>(list->objectAtIndex(i)))) list->removeObjectAtIndex(i);
        }
    }
    m_removedNow.clear();
    m_layer->m_editorUI->updateButtons();
}

void Session::applySettings(std::vector<Op> const& ops) {
    this->scanSettings();

    auto settings = m_layer->m_levelSettings;
    auto effects = settings->m_effectManager;
    bool header = false, any = false;
    for (auto const& [key, value] : ops) {
        if (!value || !m_core.remoteEdit(key, value)) continue;
        any = true;
        if (key.starts_with("h:")) {
            header = true;
        }
        else if (key.starts_with("c:")) {
            auto id = utils::numFromString<int>(key.substr(2)).unwrapOr(0);
            if (id < 1 || id > 1101) continue;
            auto color = effects->getColorAction(id);
            if (!color) continue;
            // The string leaves out anything that's at its default.
            color->m_playerColor = 0;
            color->m_blending = false;
            color->m_copyID = 0;
            color->m_copyOpacity = false;
            color->m_copyHSV = ccHSVValue { 0.f, 1.f, 1.f, false, false };
            color->m_fromOpacity = 1.f;
            color->setupFromString(*value);
            color->m_colorID = id;
            color->m_color = color->m_fromColor;
            color->m_currentOpacity = color->m_fromOpacity;
            effects->colorActionChanged(color);
        }
        else if (key == "m:song") {
            auto parts = split(*value, ',');
            if (parts.size() != 2) continue;
            m_layer->m_level->m_audioTrack = utils::numFromString<int>(parts[0]).unwrapOr(0);
            m_layer->m_level->m_songID = utils::numFromString<int>(parts[1]).unwrapOr(0);
        }
    }
    if (!any) return;

    if (header) {
        // Let the game parse the settings, then take over the values.
        if (auto from = LevelSettingsObject::objectFromString(joinSettings(m_core.items()))) {
#define LT_COPY(field) settings->field = from->field
            LT_COPY(m_startMode); LT_COPY(m_startSpeed); LT_COPY(m_startMini); LT_COPY(m_startDual);
            LT_COPY(m_mirrorMode); LT_COPY(m_rotateGameplay); LT_COPY(m_twoPlayerMode); LT_COPY(m_platformerMode);
            LT_COPY(m_songOffset); LT_COPY(m_fadeIn); LT_COPY(m_fadeOut); LT_COPY(m_dontReset);
            LT_COPY(m_backgroundIndex); LT_COPY(m_groundIndex); LT_COPY(m_fontIndex); LT_COPY(m_middleGroundIndex);
            LT_COPY(m_groundLineIndex); LT_COPY(m_isFlipped); LT_COPY(m_reverseGameplay);
            LT_COPY(m_noTimePenalty); LT_COPY(m_resetCamera); LT_COPY(m_spawnGroup); LT_COPY(m_player2SpawnGroup);
            LT_COPY(m_allowMultiRotation); LT_COPY(m_enablePlayerSqueeze); LT_COPY(m_fixGravityBug);
            LT_COPY(m_fixNegativeScale); LT_COPY(m_fixRobotJump); LT_COPY(m_dynamicLevelHeight);
            LT_COPY(m_sortGroups); LT_COPY(m_fixRadiusCollision); LT_COPY(m_enable22Changes);
            LT_COPY(m_allowStaticRotate); LT_COPY(m_reverseSync); LT_COPY(m_decreaseBoostSlide);
            LT_COPY(m_enableImpulseFix); LT_COPY(m_namedGroups); LT_COPY(m_namedGroupsOrder);
#undef LT_COPY
            if (settings->m_guidelineString != from->m_guidelineString) {
                settings->m_guidelineString = from->m_guidelineString;
                settings->m_guidelinesUpdated = true;
            }
        }
    }
    m_layer->levelSettingsUpdated();
    m_settings = this->readSettings();
}

// ---------------------------------------------------------------- network

web::WebRequest Session::request() const {
    web::WebRequest req;
    req.header("X-Room", m_room.code);
    req.header("X-Token", m_room.token);
    return req;
}

void Session::setConnected(bool connected) {
    if (m_connected == connected) return;
    m_connected = connected;
    Notification::create(
        connected ? "Collab reconnected" : "Collab connection lost, retrying...",
        connected ? NotificationIcon::Success : NotificationIcon::Warning
    )->show();
}

// Asks for news. The server holds the request open until there is some.
void Session::poll() {
    auto req = this->request();
    req.timeout(asp::Duration::fromSecs(60));
    req.param("since", m_room.seq);
    req.param("pv", m_room.presence);
    m_pollTask.spawn("LevelTogether poll", req.get(m_room.server + "/poll"), [this](web::WebResponse response) {
        this->onPoll(std::move(response));
    });
}

void Session::onPoll(web::WebResponse response) {
    if (m_ended) return;
    auto json = response.json();
    if (!response.ok() || !json) {
        if (response.code() == 404 || response.code() == 401) return this->end("The collab room has closed", true);
        this->setConnected(false);
        m_pollWait = 2.f;
        return;
    }
    this->setConnected(true);
    auto const& body = json.unwrap();
    m_room.seq = body["seq"].asInt().unwrapOr(m_room.seq);
    m_room.presence = body["pv"].asInt().unwrapOr(m_room.presence);
    if (body["resync"].asBool().unwrapOr(false)) {
        // This copy already includes everything still waiting, except the initial load.
        if (!m_loading) m_incoming.clear();
        m_incoming.push_back({ Incoming::Snapshot, parseOps(body["items"]), body["ack"].asInt().unwrapOr(0) });
    }
    else if (body["events"].isArray()) {
        for (auto const& event : body["events"]) {
            if (event["from"].asString().unwrapOrDefault() == m_room.id) {
                m_incoming.push_back({ Incoming::Receipt, {}, event["n"].asInt().unwrapOr(0) });
            }
            else m_incoming.push_back({ Incoming::Edits, parseOps(event["ops"]) });
        }
    }
    this->setPeers(body["peers"]);
    m_pollWait = 0;
}

void Session::push() {
    if (m_pushTask.isPending() || m_pushWait > 0) return;

    if (!m_batch && m_core.hasOutgoing()) m_batch = m_core.takeBatch(3000, 1'000'000);

    // Phones have no pointer, so there the middle of the screen stands in for it.
    auto win = CCDirector::get()->getWinSize();
    auto cursor = m_layer->m_objectLayer->convertToNodeSpace(GEODE_DESKTOP(getMousePos()) GEODE_MOBILE(win / 2));
    bool moved = m_cursorTimer > .15f && cursor.getDistance(m_sentCursor) > 1.f;
    if (!m_batch && !moved) return;

    auto body = matjson::Value::object();
    if (m_batch) {
        auto ops = matjson::Value::array();
        for (auto const& [key, value] : m_batch->ops) {
            auto op = matjson::Value::array();
            op.push(key);
            op.push(value ? matjson::Value(*value) : matjson::Value(nullptr));
            ops.push(std::move(op));
        }
        body["n"] = m_batch->n;
        body["ops"] = std::move(ops);
    }
    auto position = matjson::Value::array();
    position.push(std::round(cursor.x));
    position.push(std::round(cursor.y));
    body["cur"] = std::move(position);
    m_sentCursor = cursor;
    m_cursorTimer = 0;

    auto req = this->request();
    req.timeout(asp::Duration::fromSecs(60));
    req.bodyJSON(body);
    m_pushTask.spawn("LevelTogether push", req.post(m_room.server + "/push"), [this](web::WebResponse response) {
        this->onPush(std::move(response));
    });
}

void Session::onPush(web::WebResponse response) {
    if (m_ended) return;
    if (response.ok()) {
        m_batch.reset();
        m_pushWait = .08f;
        return;
    }
    auto code = response.code();
    if (code == 404 || code == 401) return this->end("The collab room has closed", true);
    if (code == 400 || code == 413) return this->end("Collab stopped: " + errorText(response), true);
    // The batch is kept and sent again. The server ignores it if it did arrive.
    this->setConnected(false);
    m_pushWait = 2.f;
}

// ---------------------------------------------------------------- the other people

static CCNode* createMarker(std::string const& id, std::string const& name) {
    static constexpr ccColor3B COLORS[] = {
        { 90, 200, 255 }, { 255, 150, 70 }, { 130, 255, 120 }, { 255, 120, 210 }, { 255, 230, 90 }, { 190, 140, 255 },
    };
    auto color = COLORS[hashOf(id) % std::size(COLORS)];
    auto node = CCNode::create();
    auto arrow = CCDrawNode::create();
    CCPoint shape[] = { { 0.f, 0.f }, { 3.5f, -11.f }, { 10.f, -7.5f } };
    arrow->drawPolygon(shape, 3, ccc4FFromccc3B(color), .6f, { 0.f, 0.f, 0.f, 1.f });
    node->addChild(arrow);
    auto label = CCLabelBMFont::create(name.c_str(), "chatFont.fnt");
    label->setAnchorPoint({ 0.f, 1.f });
    label->setPosition({ 9.f, -9.f });
    label->setScale(.6f);
    label->setColor(color);
    node->addChild(label);
    return node;
}

void Session::setPeers(matjson::Value const& json) {
    if (!json.isArray()) return;
    std::map<std::string, Peer> next;
    for (auto const& entry : json) {
        auto id = entry["id"].asString().unwrapOrDefault();
        if (id.empty()) continue;
        CCPoint at { float(entry["x"].asDouble().unwrapOr(0)), float(entry["y"].asDouble().unwrapOr(0)) };
        if (auto it = m_peers.find(id); it != m_peers.end()) {
            it->second.target = at;
            next.insert(m_peers.extract(it));
            continue;
        }
        Peer peer { entry["name"].asString().unwrapOr("Player"), at };
        peer.node = createMarker(id, peer.name);
        peer.node->setPosition(at);
        m_layer->m_objectLayer->addChild(peer.node, 10000);
        if (m_peersKnown || m_room.host) {
            Notification::create(peer.name + " joined", NotificationIcon::Info)->show();
        }
        next.emplace(id, std::move(peer));
    }
    for (auto& [_, peer] : m_peers) {
        if (peer.node) peer.node->removeFromParent();
        Notification::create(peer.name + " left", NotificationIcon::Info)->show();
    }
    m_peers = std::move(next);
    m_peersKnown = true;
}

void Session::updatePeers(float dt) {
    auto zoom = m_layer->m_objectLayer->getScale();
    bool visible = m_layer->m_playbackMode == PlaybackMode::Not;
    for (auto& [_, peer] : m_peers) {
        auto at = peer.node->getPosition();
        peer.node->setPosition(at + (peer.target - at) * std::min(1.f, dt * 12.f));
        peer.node->setScale(zoom > 0 ? 1.f / zoom : 1.f);
        peer.node->setVisible(visible);
    }
}

void Session::jumpTo(std::string const& peerId) {
    auto it = m_peers.find(peerId);
    if (it == m_peers.end()) return;
    auto view = m_layer->m_objectLayer;
    auto win = CCDirector::get()->getWinSize();
    view->setPosition(win / 2 - it->second.target * view->getScale());
    m_layer->m_editorUI->constrainGameLayerPosition();
    m_layer->m_editorUI->updateSlider();
}

} // namespace lt
