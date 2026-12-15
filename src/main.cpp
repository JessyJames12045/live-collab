#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/Notification.hpp>
#include <random>

using namespace geode::prelude;

// ---------------------------------------------------------------
// CollabClient: talks to the relay server with simple HTTP polling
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

    std::string baseUrl() {
        auto url = Mod::get()->getSettingValue<std::string>("server-url");
        while (!url.empty() && url.back() == '/') url.pop_back();
        return url;
    }

    void start(std::string const& code);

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

    void onMessage(matjson::Value const& msg) {
        // Step 2 will apply received editor changes here.
        auto type = msg["type"].asString().unwrapOr("");
        if (type == "ping") {
            auto text = msg["text"].asString().unwrapOr("hello");
            Notification::create("Friend: " + text, NotificationIcon::Info)->show();
        }
        else {
            log::info("Collab got message of type {}", type);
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
            return ret;
        }
        delete ret;
        return nullptr;
    }

    void tick(float) {
        CollabClient::get().poll();
    }
};

void CollabClient::start(std::string const& code) {
    room = code;
    lastSeq = 0;
    busy = false;
    announcedConnected = false;
    active = true;

    std::random_device rd;
    clientId = fmt::format("{:08x}", rd());

    auto scene = CCDirector::get()->getRunningScene();
    if (!scene) return;
    if (auto old = scene->getChildByID("collab-poller"_spr)) {
        old->removeFromParent();
    }
    auto poller = CollabPoller::create();
    poller->setID("collab-poller"_spr);
    scene->addChild(poller);

    Notification::create(
        "Joining room " + code + "... (server may take up to a minute to wake)",
        NotificationIcon::Loading
    )->show();
}

// ---------------------------------------------------------------
// Popup: type a room code, connect, send a test message
// ---------------------------------------------------------------
class CollabPopup : public Popup {
protected:
    TextInput* m_input = nullptr;

    bool init() {
        if (!Popup::init(260.f, 160.f)) return false;
        this->setTitle("Live Collab");

        m_input = TextInput::create(180.f, "Room code");
        m_input->setCommonFilter(CommonFilter::Alphanumeric);
        m_input->setMaxCharCount(12);
        if (!CollabClient::get().room.empty()) {
            m_input->setString(CollabClient::get().room);
        }
        m_mainLayer->addChildAtPosition(m_input, Anchor::Center, {0.f, 20.f});

        auto connectBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Connect"), this, menu_selector(CollabPopup::onConnect)
        );
        m_buttonMenu->addChildAtPosition(connectBtn, Anchor::Bottom, {-55.f, 40.f});

        auto testBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Test"), this, menu_selector(CollabPopup::onTest)
        );
        m_buttonMenu->addChildAtPosition(testBtn, Anchor::Bottom, {55.f, 40.f});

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
// Collab button in the editor pause menu
// ---------------------------------------------------------------
class $modify(CollabPauseLayer, EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;

        auto winSize = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->setPosition({winSize.width - 55.f, 35.f});

        auto btn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Collab"), this, menu_selector(CollabPauseLayer::onCollab)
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
