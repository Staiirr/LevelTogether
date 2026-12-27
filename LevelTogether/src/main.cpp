#include "Session.hpp"
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/modify/LevelBrowserLayer.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>

using namespace geode::prelude;
using namespace lt;

static CCMenuItemSpriteExtra* textButton(char const* text, char const* background, float scale, geode::Function<void(CCMenuItemSpriteExtra*)> callback) {
    auto sprite = ButtonSprite::create(text, "goldFont.fnt", background, .8f);
    sprite->setScale(scale);
    return CCMenuItemExt::createSpriteExtra(sprite, std::move(callback));
}

static std::string normalizeServer(std::string url) {
    url = utils::string::trim(url);
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.empty() || url.find("://") != std::string::npos) return url;
    // Bare "192.168.1.5:8765" is someone's own computer; a bare domain is a hosted server.
    return (url.find(':') != std::string::npos ? "http://" : "https://") + url;
}

// Hosts the open level, or joins a room, depending on whether it's given an editor.
class ConnectPopup : public geode::Popup {
    LevelEditorLayer* m_editor = nullptr;
    TextInput* m_name = nullptr;
    TextInput* m_server = nullptr;
    TextInput* m_code = nullptr;
    CCMenuItemSpriteExtra* m_button = nullptr;
    async::TaskHolder<web::WebResponse> m_task;

    bool init(LevelEditorLayer* editor) {
        if (!Popup::init(320.f, editor ? 190.f : 235.f)) return false;
        m_editor = editor;
        this->setTitle(editor ? "Host Collab" : "Join Collab");

        float y = m_size.height - 65.f;
        auto addInput = [&](char const* label, char const* placeholder, std::string const& value, size_t limit) {
            auto input = TextInput::create(270.f, placeholder, "chatFont.fnt");
            input->setLabel(label);
            input->setCommonFilter(CommonFilter::Any);
            input->setMaxCharCount(limit);
            input->setString(value);
            m_mainLayer->addChildAtPosition(input, Anchor::Bottom, { 0.f, y });
            y -= 48.f;
            return input;
        };
        auto mod = Mod::get();
        m_name = addInput("Your name", "Name", mod->getSavedValue<std::string>("name", GJAccountManager::sharedState()->m_username), 20);
        m_server = addInput("Server address", "http://192.168.1.5:8765", mod->getSavedValue<std::string>("server"), 200);
        if (!editor) m_code = addInput("Room code", "ABCD2345", mod->getSavedValue<std::string>("last-code"), 8);

        m_button = textButton(editor ? "Host" : "Join", "GJ_button_01.png", .8f, [this](auto) { this->connect(); });
        m_buttonMenu->addChildAtPosition(m_button, Anchor::Bottom, { 0.f, 25.f });
        return true;
    }

    void connect() {
        auto server = normalizeServer(m_server->getString());
        auto code = m_code ? utils::string::toUpper(utils::string::trim(m_code->getString())) : "";
        if (server.empty()) return Notification::create("Enter the server address", NotificationIcon::Warning)->show();
        if (m_code && code.empty()) return Notification::create("Enter the room code", NotificationIcon::Warning)->show();

        auto mod = Mod::get();
        mod->setSavedValue<std::string>("name", m_name->getString());
        mod->setSavedValue<std::string>("server", m_server->getString());

        auto body = matjson::makeObject({ { "v", PROTOCOL }, { "name", m_name->getString() } });
        if (m_code) body["code"] = code;

        m_button->setEnabled(false);
        web::WebRequest req;
        req.timeout(asp::Duration::fromSecs(90)); // free hosts can take a minute to wake up
        req.bodyJSON(body);
        Notification::create("Connecting...", NotificationIcon::Loading)->show();
        m_task.spawn(req.post(server + (m_code ? "/join" : "/create")), [this, server](web::WebResponse response) {
            this->onResponse(server, std::move(response));
        });
    }

    void onResponse(std::string const& server, web::WebResponse response) {
        m_button->setEnabled(true);
        auto fail = [](std::string const& why) { FLAlertLayer::create("Collab", why, "OK")->show(); };
        if (!response.ok()) return fail(errorText(response));
        auto json = response.json();
        if (!json) return fail("That address is not a LevelTogether server");
        auto info = RoomInfo::parse(json.unwrap(), server, m_editor != nullptr);
        if (!info) return fail(info.unwrapErr());

        auto room = std::move(info).unwrap();
        auto code = room.code;
        Mod::get()->setSavedValue<std::string>("last-code", code);
        if (m_editor) {
            Session::start(m_editor, std::move(room));
            utils::clipboard::write(code);
            Ref<ConnectPopup> keep = this;
            this->onClose(nullptr);
            FLAlertLayer::create("Collab started", fmt::format("Room code: <cy>{}</c>\nIt has been copied, so you can paste it to your friend.", code), "OK")->show();
        }
        else {
            Session::openJoined(std::move(room));
        }
    }

public:
    static ConnectPopup* create(LevelEditorLayer* editor) {
        auto ret = new ConnectPopup();
        if (ret->init(editor)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// Shown instead while a collab is running.
class StatusPopup : public geode::Popup {
    bool init() {
        if (!Popup::init(300.f, 230.f)) return false;
        auto session = Session::get();
        if (!session) return false;
        this->setTitle("Collab");

        auto code = session->code();
        auto label = CCLabelBMFont::create(("Room: " + code).c_str(), "bigFont.fnt");
        label->setScale(.5f);
        m_mainLayer->addChildAtPosition(label, Anchor::Top, { 0.f, -48.f });
        auto state = CCLabelBMFont::create(
            !session->connected() ? "Reconnecting..." : session->loading() ? "Loading the level..." : "Connected", "chatFont.fnt"
        );
        state->setScale(.6f);
        m_mainLayer->addChildAtPosition(state, Anchor::Top, { 0.f, -66.f });

        // At most five fit; the rest are still in the room.
        float y = -92.f;
        int shown = 0;
        for (auto const& [id, peer] : session->peers()) {
            if (++shown > 5) break;
            auto name = CCLabelBMFont::create(peer.name.c_str(), "bigFont.fnt");
            name->setAnchorPoint({ 0.f, .5f });
            name->limitLabelWidth(150.f, .4f, .1f);
            m_mainLayer->addChildAtPosition(name, Anchor::Top, { -110.f, y });
            m_buttonMenu->addChildAtPosition(textButton("Go to", "GJ_button_04.png", .5f, [this, id = id](auto) {
                if (auto session = Session::get()) session->jumpTo(id);
                this->onClose(nullptr);
            }), Anchor::Top, { 90.f, y });
            y -= 20.f;
        }
        if (!shown) {
            auto alone = CCLabelBMFont::create("Nobody else is here yet", "chatFont.fnt");
            alone->setScale(.6f);
            m_mainLayer->addChildAtPosition(alone, Anchor::Top, { 0.f, y });
        }

        m_buttonMenu->addChildAtPosition(textButton("Copy code", "GJ_button_01.png", .6f, [code](auto) {
            utils::clipboard::write(code);
            Notification::create("Room code copied", NotificationIcon::Success)->show();
        }), Anchor::Bottom, { -60.f, 25.f });
        m_buttonMenu->addChildAtPosition(textButton("Leave", "GJ_button_06.png", .6f, [this](auto) {
            if (auto session = Session::get()) session->end("You left the collab. This level is now your own copy.", false);
            this->onClose(nullptr);
        }), Anchor::Bottom, { 70.f, 25.f });
        return true;
    }

public:
    static StatusPopup* create() {
        auto ret = new StatusPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// Uses one of the game's menus if the Node IDs mod has named it, or a corner otherwise.
static void placeButton(CCNode* layer, char const* menuID, CCPoint fallback, CCMenuItemSpriteExtra* button) {
    button->setID("collab-button"_spr);
    if (auto menu = layer->getChildByID(menuID)) {
        menu->addChild(button);
        menu->updateLayout();
        return;
    }
    auto menu = CCMenu::create();
    menu->setID("collab-menu"_spr);
    menu->setPosition(fallback);
    menu->addChild(button);
    layer->addChild(menu, 10);
}

class $modify(EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;
        auto win = CCDirector::get()->getWinSize();
        placeButton(this, "guidelines-menu", { win.width / 2, win.height - 14.f }, textButton("Collab", "GJ_button_02.png", .5f, [editor](auto) {
            if (Session::get()) {
                if (auto popup = StatusPopup::create()) popup->show();
            }
            else if (auto popup = ConnectPopup::create(editor)) popup->show();
        }));
        return true;
    }
};

class $modify(LevelBrowserLayer) {
    bool init(GJSearchObject* search) {
        if (!LevelBrowserLayer::init(search)) return false;
        if (search->m_searchType != SearchType::MyLevels) return true;
        placeButton(this, "new-level-menu", { 40.f, 80.f }, textButton("Join\nCollab", "GJ_button_02.png", .6f, [](auto) {
            if (auto popup = ConnectPopup::create(nullptr)) popup->show();
        }));
        return true;
    }
};
