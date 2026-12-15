#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Notification.hpp>
#include <random>
#include <unordered_map>

using namespace geode::prelude;

static std::string joinIds(std::vector<std::string> const& ids) {
    std::string out;
    for (size_t i = 0; i < ids.size(); i++) {
        if (i) out += ",";
        out += ids[i];
    }
    return out;
}

static std::vector<std::string> splitIds(std::string const& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static std::string withSemicolon(std::string s) {
    if (s.empty() || s.back() != ';') s += ";";
    return s;
}

// ---------------------------------------------------------------
// CollabClient: relay server over HTTP polling + object syncing
// ---------------------------------------------------------------
class CollabClient {
public:
    static CollabClient& get() {
        static CollabClient inst;
        return inst;
    }

    std::string room;
    std::string clientId;
    int64_t lastSeq = 0;
    bool active = false;
    bool busy = false;
    bool announcedConnected = false;
    bool applying = false; // true while we apply a friend's edit (prevents echo loops)
    int counter = 0;

    // shared object id <-> local object
    std::unordered_map<std::string, GameObject*> byId;
    std::unordered_map<GameObject*, std::string> byObj;
    // last save string we know both sides have, and edits waiting to settle
    std::unordered_map<std::string, std::string> lastSent;
    std::unordered_map<std::string, std::string> pending;

    void track(GameObject* obj, std::string const& id) {
        byId[id] = obj;
        byObj[obj] = id;
        if (auto ed = LevelEditorLayer::get()) {
            lastSent[id] = withSemicolon(obj->getSaveString(ed));
        }
    }

    std::string baseUrl() {
        auto url = Mod::get()->getSettingValue<std::string>("server-url");
        while (!url.empty() && url.back() == '/') url.pop_back();
        return url;
    }

    std::string newId() {
        return fmt::format("{}-{}", clientId, ++counter);
    }

    void start(std::string const& code);

    void stop() {
        active = false;
        busy = false;
        byId.clear();
        byObj.clear();
        lastSent.clear();
        pending.clear();
    }

    void poll() {
        if (!active || busy) return;
        busy = true;
        auto url = fmt::format(
            "{}/poll?room={}&client={}&since={}",
            baseUrl(), room, clientId, lastSeq
        );
        async::spawn(web::WebRequest().get(url), [this](web::WebResponse res) {
            busy = false;
            if (!active) return;
            if (!res.ok()) return; // server asleep or no internet: just retry
            auto json = res.json();
            if (json.isErr()) return;
            auto value = json.unwrap();

            if (!announcedConnected) {
                announcedConnected = true;
                Notification::create("Collab connected!", NotificationIcon::Success)->show();
            }

            auto msgs = value["msgs"];
            if (msgs.isArray()) {
                for (size_t i = 0; i < msgs.size(); i++) {
                    this->onMessage(msgs[i]["msg"]);
                }
            }
            lastSeq = value["seq"].asInt().unwrapOr(lastSeq);
        });
    }

    void sendMsg(matjson::Value const& msg) {
        if (!active) return;
        matjson::Value body;
        body["room"] = room;
        body["client"] = clientId;
        body["msg"] = msg;
        async::spawn(
            web::WebRequest().bodyJSON(body).post(this->baseUrl() + "/send"),
            [](web::WebResponse res) {
                if (!res.ok()) log::warn("Collab send failed: {}", res.code());
            }
        );
    }

    void sendAdd(std::vector<std::string> const& ids, std::string const& data) {
        matjson::Value m;
        m["type"] = "add";
        m["ids"] = joinIds(ids);
        m["data"] = data;
        this->sendMsg(m);
    }

    void sendDel(std::string const& id) {
        matjson::Value m;
        m["type"] = "del";
        m["ids"] = id;
        this->sendMsg(m);
    }

    // Send every object that is currently in the editor to the room.
    void sendWholeLevel() {
        auto editor = LevelEditorLayer::get();
        if (!editor || !active || !editor->m_objects) return;

        std::vector<std::string> ids;
        std::string data;
        int total = 0;
        auto flush = [&] {
            if (!ids.empty()) {
                this->sendAdd(ids, data);
                ids.clear();
                data.clear();
            }
        };
        for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) {
            if (!obj || byObj.contains(obj)) continue;
            auto id = this->newId();
            this->track(obj, id);
            ids.push_back(id);
            data += withSemicolon(obj->getSaveString(editor));
            total++;
            if (ids.size() >= 150) flush();
        }
        flush();
        Notification::create(
            fmt::format("Sent {} objects", total), NotificationIcon::Success
        )->show();
    }

    void sendUpd(std::string const& id, std::string const& data) {
        matjson::Value m;
        m["type"] = "upd";
        m["ids"] = id;
        m["data"] = data;
        this->sendMsg(m);
    }

    // Detect edits (move/rotate/scale/color/group/trigger settings) on selected
    // objects. An edit is sent once it stops changing for one tick, so dragging
    // doesn't flood the server.
    void checkEdits() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_editorUI || !editor->m_objects) return;
        auto ui = editor->m_editorUI;

        std::vector<GameObject*> check;
        if (ui->m_selectedObjects) {
            for (auto obj : CCArrayExt<GameObject*>(ui->m_selectedObjects)) {
                if (obj) check.push_back(obj);
            }
        }
        if (ui->m_selectedObject) check.push_back(ui->m_selectedObject);
        // also finish edits whose object was deselected before they settled
        for (auto const& [id, _] : pending) {
            auto it = byId.find(id);
            if (it != byId.end() && editor->m_objects->containsObject(it->second)) {
                check.push_back(it->second);
            }
        }

        for (auto obj : check) {
            auto it = byObj.find(obj);
            if (it == byObj.end()) continue;
            auto id = it->second;
            auto cur = withSemicolon(obj->getSaveString(editor));
            auto& last = lastSent[id];
            if (cur == last) {
                pending.erase(id);
                continue;
            }
            auto p = pending.find(id);
            if (p != pending.end() && p->second == cur) {
                this->sendUpd(id, cur);
                last = cur;
                pending.erase(id);
            } else {
                pending[id] = cur;
            }
        }
    }

    void onMessage(matjson::Value const& msg) {
        auto type = msg["type"].asString().unwrapOr("");
        auto editor = LevelEditorLayer::get();

        if (type == "ping") {
            auto text = msg["text"].asString().unwrapOr("hello");
            Notification::create("Friend: " + text, NotificationIcon::Info)->show();
        }
        else if (type == "add" && editor) {
            auto ids = splitIds(msg["ids"].asString().unwrapOr(""));
            auto data = msg["data"].asString().unwrapOr("");
            if (data.empty()) return;

            applying = true;
            auto created = editor->createObjectsFromString(data, true, true);
            applying = false;

            if (created) {
                size_t i = 0;
                for (auto obj : CCArrayExt<GameObject*>(created)) {
                    if (i < ids.size() && obj) {
                        this->track(obj, ids[i]);
                    }
                    i++;
                }
            }
        }
        else if (type == "upd" && editor) {
            auto id = msg["ids"].asString().unwrapOr("");
            auto data = msg["data"].asString().unwrapOr("");
            if (id.empty() || data.empty()) return;

            applying = true;
            // replace the old version of the object with the edited one
            auto it = byId.find(id);
            if (it != byId.end()) {
                auto old = it->second;
                byId.erase(it);
                byObj.erase(old);
                if (editor->m_objects && editor->m_objects->containsObject(old)) {
                    if (editor->m_editorUI) editor->m_editorUI->deselectObject(old);
                    editor->removeObject(old, true);
                }
            }
            auto created = editor->createObjectsFromString(data, true, true);
            applying = false;
            pending.erase(id);

            if (created) {
                for (auto obj : CCArrayExt<GameObject*>(created)) {
                    if (obj) { this->track(obj, id); break; }
                }
            }
        }
        else if (type == "del" && editor) {
            for (auto const& id : splitIds(msg["ids"].asString().unwrapOr(""))) {
                auto it = byId.find(id);
                if (it == byId.end()) continue;
                auto obj = it->second;
                byId.erase(it);
                byObj.erase(obj);
                lastSent.erase(id);
                pending.erase(id);
                // only touch the object if it still exists in the editor
                if (!editor->m_objects || !editor->m_objects->containsObject(obj)) continue;
                if (editor->m_editorUI) editor->m_editorUI->deselectObject(obj);
                applying = true;
                editor->removeObject(obj, true);
                applying = false;
            }
        }
    }
};

// A tiny node that lives in the editor scene and polls on a timer.
// When you leave the editor, the scene (and this node) disappears.
class CollabPoller : public CCNode {
public:
    static CollabPoller* create() {
        auto ret = new CollabPoller();
        if (ret->init()) {
            ret->autorelease();
            ret->schedule(schedule_selector(CollabPoller::tick), 0.4f);
            ret->schedule(schedule_selector(CollabPoller::editTick), 0.3f);
            return ret;
        }
        delete ret;
        return nullptr;
    }

    void tick(float) {
        CollabClient::get().poll();
    }

    void editTick(float) {
        CollabClient::get().checkEdits();
    }

    void onExit() override {
        CCNode::onExit();
        CollabClient::get().stop(); // leaving the editor ends the session
    }
};

void CollabClient::start(std::string const& code) {
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene) return;
    if (auto old = scene->getChildByID("collab-poller"_spr)) {
        old->removeFromParent(); // calls stop()
    }

    room = code;
    lastSeq = 0;
    busy = false;
    announcedConnected = false;
    applying = false;
    counter = 0;
    byId.clear();
    byObj.clear();
    lastSent.clear();
    pending.clear();
    active = true;

    std::random_device rd;
    clientId = fmt::format("{:08x}", rd());

    auto poller = CollabPoller::create();
    poller->setID("collab-poller"_spr);
    scene->addChild(poller);

    Notification::create(
        "Joining room " + code + "... (server may take up to a minute to wake)",
        NotificationIcon::Loading
    )->show();
}

// ---------------------------------------------------------------
// Editor hooks: send my edits to the room
// ---------------------------------------------------------------
class $modify(CollabEditor, LevelEditorLayer) {
    GameObject* createObject(int key, CCPoint position, bool noUndo) {
        auto obj = LevelEditorLayer::createObject(key, position, noUndo);
        auto& c = CollabClient::get();
        if (obj && c.active && !c.applying && !c.byObj.contains(obj)) {
            auto id = c.newId();
            c.track(obj, id);
            c.sendAdd({id}, withSemicolon(obj->getSaveString(this)));
        }
        return obj;
    }

    // paste, undo/redo and similar actions create objects this way
    CCArray* createObjectsFromString(std::string const& str, bool noUndo, bool noLimit) {
        auto arr = LevelEditorLayer::createObjectsFromString(str, noUndo, noLimit);
        auto& c = CollabClient::get();
        if (arr && c.active && !c.applying) {
            std::vector<std::string> ids;
            std::string data;
            for (auto obj : CCArrayExt<GameObject*>(arr)) {
                if (!obj || c.byObj.contains(obj)) continue;
                auto id = c.newId();
                c.track(obj, id);
                ids.push_back(id);
                data += withSemicolon(obj->getSaveString(this));
            }
            if (!ids.empty()) c.sendAdd(ids, data);
        }
        return arr;
    }

    void removeObject(GameObject* obj, bool noUndo) {
        auto& c = CollabClient::get();
        if (obj && c.active) {
            auto it = c.byObj.find(obj);
            if (it != c.byObj.end()) {
                auto id = it->second;
                c.byObj.erase(it);
                c.byId.erase(id);
                c.lastSent.erase(id);
                c.pending.erase(id);
                if (!c.applying) c.sendDel(id);
            }
        }
        LevelEditorLayer::removeObject(obj, noUndo);
    }
};

// ---------------------------------------------------------------
// Popup: room code, connect, test, send level
// ---------------------------------------------------------------
class CollabPopup : public Popup {
protected:
    TextInput* m_input = nullptr;

    bool init() {
        if (!Popup::init(270.f, 200.f)) return false;
        this->setTitle("Live Collab");

        m_input = TextInput::create(180.f, "Room code");
        m_input->setCommonFilter(CommonFilter::Alphanumeric);
        m_input->setMaxCharCount(12);
        if (!CollabClient::get().room.empty()) {
            m_input->setString(CollabClient::get().room);
        }
        m_mainLayer->addChildAtPosition(m_input, Anchor::Center, {0.f, 50.f});

        auto connectBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Connect"), this, menu_selector(CollabPopup::onConnect)
        );
        m_buttonMenu->addChildAtPosition(connectBtn, Anchor::Center, {-55.f, 5.f});

        auto testBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Test"), this, menu_selector(CollabPopup::onTest)
        );
        m_buttonMenu->addChildAtPosition(testBtn, Anchor::Center, {55.f, 5.f});

        auto levelBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Send my level"), this, menu_selector(CollabPopup::onSendLevel)
        );
        m_buttonMenu->addChildAtPosition(levelBtn, Anchor::Center, {0.f, -45.f});

        return true;
    }

    void onConnect(CCObject*) {
        auto code = m_input->getString();
        if (code.empty()) {
            FLAlertLayer::create("Oops", "Enter a room code first.", "OK")->show();
            return;
        }
        CollabClient::get().start(code);
        this->onClose(nullptr);
    }

    void onTest(CCObject*) {
        if (!CollabClient::get().active) {
            FLAlertLayer::create("Oops", "Connect to a room first.", "OK")->show();
            return;
        }
        matjson::Value msg;
        msg["type"] = "ping";
        msg["text"] = "hello from your friend!";
        CollabClient::get().sendMsg(msg);
        Notification::create("Test sent", NotificationIcon::Success)->show();
    }

    void onSendLevel(CCObject*) {
        if (!CollabClient::get().active) {
            FLAlertLayer::create("Oops", "Connect to a room first.", "OK")->show();
            return;
        }
        CollabClient::get().sendWholeLevel();
    }

public:
    static CollabPopup* create() {
        auto ret = new CollabPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// ---------------------------------------------------------------
// Collab button in the editor pause menu (small, top-left)
// ---------------------------------------------------------------
class $modify(CollabPauseLayer, EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;

        auto winSize = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->setPosition({60.f, winSize.height - 30.f});

        auto spr = ButtonSprite::create("Collab");
        spr->setScale(0.6f);
        auto btn = CCMenuItemSpriteExtra::create(
            spr, this, menu_selector(CollabPauseLayer::onCollab)
        );
        btn->setID("collab-button"_spr);
        menu->addChild(btn);
        this->addChild(menu);
        return true;
    }

    void onCollab(CCObject*) {
        if (auto popup = CollabPopup::create()) popup->show();
    }
};
