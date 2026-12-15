#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/utils/web.hpp>

using namespace geode::prelude;

// ---- Connection manager (singleton) ----
class CollabClient {
public:
    static CollabClient& get() {
        static CollabClient inst;
        return inst;
    }

    std::string room;
    bool connected = false;

    void connect(std::string const& roomCode) {
        room = roomCode;
        auto url = Mod::get()->getSettingValue<std::string>("server-url");
        log::info("Connecting to {} room {}", url, room);

        m_listener.bind([this](web::WebSocketEvent* ev) {
            if (ev->isOpen()) {
                connected = true;
                m_socket.send(matjson::makeObject({
                    {"type", "join"}, {"room", room}
                }).dump());
                Notification::create("Collab connected!", NotificationIcon::Success)->show();
            }
            else if (auto msg = ev->getMessage()) {
                onMessage(*msg);
            }
            else if (ev->isClosed()) {
                connected = false;
                Notification::create("Collab disconnected", NotificationIcon::Error)->show();
            }
        });
        m_listener.setFilter(m_socket.open(url));
    }

    void send(matjson::Value const& v) {
        if (connected) m_socket.send(v.dump());
    }

    void onMessage(std::string const& raw) {
        // Step 2 will apply received edits to the editor here.
        log::info("Received: {}", raw);
        Notification::create("Got: " + raw, NotificationIcon::Info)->show();
    }

private:
    web::WebSocket m_socket;
    EventListener<web::WebSocketFilter> m_listener;
};

// ---- Popup: type a room code and connect ----
class CollabPopup : public Popup<> {
protected:
    TextInput* m_input = nullptr;

    bool setup() override {
        this->setTitle("Live Collab");

        m_input = TextInput::create(180.f, "Room code", "bigFont.fnt");
        m_input->setFilter("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789");
        m_input->setMaxCharCount(12);
        m_input->setPosition(m_mainLayer->getContentSize() / 2 + CCPoint(0, 15));
        m_mainLayer->addChild(m_input);

        auto btn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Connect"), this, menu_selector(CollabPopup::onConnect)
        );
        m_buttonMenu->addChild(btn);
        btn->setPosition(m_buttonMenu->convertToNodeSpace(
            m_mainLayer->convertToWorldSpace(CCPoint(m_mainLayer->getContentSize().width / 2, 35.f))
        ));
        return true;
    }

    void onConnect(CCObject*) {
        auto code = m_input->getString();
        if (code.empty()) {
            FLAlertLayer::create("Oops", "Enter a room code first.", "OK")->show();
            return;
        }
        CollabClient::get().connect(code);
        this->onClose(nullptr);
    }

public:
    static CollabPopup* create() {
        auto ret = new CollabPopup();
        if (ret->initAnchored(260.f, 150.f)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

// ---- Add a Collab button to the editor pause menu ----
class $modify(CollabPauseLayer, EditorPauseLayer) {
    bool init(LevelEditorLayer* lel) {
        if (!EditorPauseLayer::init(lel)) return false;

        auto menu = this->getChildByID("guidelines-menu");
        if (!menu) menu = this->getChildByType<CCMenu>(0);

        auto btn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Collab", "bigFont.fnt", "GJ_button_01.png", 0.6f),
            this, menu_selector(CollabPauseLayer::onCollab)
        );
        btn->setID("collab-button"_spr);
        if (menu) {
            menu->addChild(btn);
            menu->updateLayout();
        }
        return true;
    }

    void onCollab(CCObject*) {
        CollabPopup::create()->show();
    }
};
