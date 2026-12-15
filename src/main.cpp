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
#include <deque>
#include <unordered_set>
#include <cmath>
#include <algorithm>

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

// value of a key in a "key,value,key,value;" level header
static std::string headerValue(std::string const& header, std::string const& key) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : header) {
        if (c == ',') { parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    parts.push_back(cur);
    for (size_t i = 0; i + 1 < parts.size(); i += 2) {
        if (parts[i] == key) {
            auto v = parts[i + 1];
            while (!v.empty() && (v.back() == ';' || v.back() == '\n')) v.pop_back();
            return v;
        }
    }
    return "";
}

// the object string without its x/y position (keys 2 and 3)
static std::string stripPos(std::string const& str) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : str) {
        if (c == ',') { parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    parts.push_back(cur);
    std::string out;
    for (size_t i = 0; i + 1 < parts.size(); i += 2) {
        if (parts[i] != "2" && parts[i] != "3") out += parts[i] + "," + parts[i + 1] + ",";
    }
    return out;
}

static ccColor4F peerColor(std::string const& id) {
    static const ccColor4F palette[] = {
        {1.f, 0.35f, 0.35f, 1.f}, {0.3f, 0.8f, 1.f, 1.f}, {0.4f, 1.f, 0.4f, 1.f},
        {1.f, 0.85f, 0.2f, 1.f}, {0.85f, 0.45f, 1.f, 1.f}, {1.f, 0.6f, 0.2f, 1.f}
    };
    return palette[std::hash<std::string>{}(id) % 6];
}

static std::string myName() {
    std::string n;
    if (auto am = GJAccountManager::get()) n = am->m_username;
    if (n.empty()) n = GameManager::get()->m_playerName;
    if (n.empty()) n = "Player";
    return n;
}

static std::unordered_map<std::string, std::string> parseHeader(std::string const& header) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : header) {
        if (c == ',') { parts.push_back(cur); cur.clear(); }
        else cur += c;
    }
    parts.push_back(cur);
    std::unordered_map<std::string, std::string> out;
    for (size_t i = 0; i + 1 < parts.size(); i += 2) {
        auto v = parts[i + 1];
        while (!v.empty() && (v.back() == ';' || v.back() == '\n')) v.pop_back();
        out[parts[i]] = v;
    }
    return out;
}

static int channelCount(std::string const& colors) {
    if (colors.empty()) return 0;
    return 1 + (int)std::count(colors.begin(), colors.end(), '|');
}

// A string that changes only when real level settings / colors / song change
static std::string settingsSnapshot(LevelEditorLayer* ed) {
    auto st = ed ? ed->m_levelSettings : nullptr;
    auto lv = ed ? ed->m_level : nullptr;
    if (!st || !lv) return "";
    std::string out = headerValue(st->getSaveString(), "kS38");
    auto add = [&](auto const& v) { out += "#"; out += fmt::to_string(v); };
    add((int)st->m_startMode); add((int)st->m_startSpeed); add((int)st->m_startMini);
    add((int)st->m_startDual); add((int)st->m_mirrorMode); add((int)st->m_rotateGameplay);
    add((int)st->m_twoPlayerMode); add((int)st->m_platformerMode); add(st->m_songOffset);
    add((int)st->m_fadeIn); add((int)st->m_fadeOut); add(st->m_backgroundIndex);
    add(st->m_groundIndex); add(st->m_middleGroundIndex); add(st->m_fontIndex);
    add((int)st->m_reverseGameplay); add(st->m_spawnGroup); add((int)st->m_noTimePenalty);
    add((int)st->m_isFlipped); add((int)st->m_resetCamera); add(st->m_groundLineIndex);
    add((int)st->m_dontReset); add((int)st->m_startsWithStartPos);
    add((int)lv->m_songID); add((int)lv->m_audioTrack);
    add(std::string(lv->m_songIDs)); add(std::string(lv->m_sfxIDs));
    return out;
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
    std::string lastSettings;

    // messages are sent one at a time, in order
    std::deque<matjson::Value> outbox;
    bool sending = false;
    int attempts = 0;

    // shared object id <-> local object
    std::unordered_map<std::string, GameObject*> byId;
    std::unordered_map<GameObject*, std::string> byObj;
    // last save string we know both sides have, and edits waiting to settle
    std::unordered_map<std::string, std::string> lastSent;
    std::unordered_map<std::string, std::string> pending;

    // other people in the room (their view position and selection)
    struct Peer {
        std::string name;
        std::vector<std::string> sel;
        bool hasView = false;
        CCPoint view = {0.f, 0.f};
        float w = 0.f, h = 0.f; // size of their screen in level units
        int icon = 1;
        ccColor3B c1 = {255, 255, 255};
        ccColor3B c2 = {255, 255, 255};
    };
    std::unordered_map<std::string, Peer> peers;
    Ref<CCDrawNode> overlay;
    std::unordered_map<std::string, Ref<CCLabelBMFont>> labels;
    std::unordered_map<std::string, Ref<SimplePlayer>> icons;
    std::unordered_map<std::string, int> iconIds;
    bool presenceBusy = false;
    int presenceTick = 0;
    std::string lastPresenceKey;
    int session = 0;
    bool baselineSettings = false;

    // arrows/icons at the screen edge for people who are far away
    struct HudItem {
        Ref<CCNode> root;
        Ref<SimplePlayer> icon;
        Ref<CCLabelBMFont> label;
        Ref<CCDrawNode> arrow;
        int iconId = -1;
    };
    Ref<CCNode> hud;
    std::unordered_map<std::string, HudItem> hudItems;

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
        outbox.clear();
        sending = false;
        peers.clear();
        presenceBusy = false;
        lastPresenceKey.clear();
        if (overlay) overlay->removeFromParent();
        overlay = nullptr;
        for (auto& [k, l] : labels) {
            if (l) l->removeFromParent();
        }
        labels.clear();
        for (auto& [k, ic] : icons) {
            if (ic) ic->removeFromParent();
        }
        icons.clear();
        iconIds.clear();
        if (hud) hud->removeFromParent();
        hud = nullptr;
        hudItems.clear();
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
            if (auto ed = LevelEditorLayer::get()) {
                if ((int)ed->m_playbackMode != 0) return; // preview running: handle messages afterwards
            }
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

            // who else is here, where they look and what they select
            auto pres = value["presence"];
            std::unordered_map<std::string, Peer> np;
            if (pres.isArray()) {
                for (size_t i = 0; i < pres.size(); i++) {
                    auto cid = pres[i]["client"].asString().unwrapOr("");
                    auto m = pres[i]["msg"];
                    if (cid.empty()) continue;
                    Peer pr;
                    pr.name = m["name"].asString().unwrapOr("Friend");
                    pr.hasView = true;
                    pr.view = CCPoint(
                        (float)m["x"].asDouble().unwrapOr(0.0),
                        (float)m["y"].asDouble().unwrapOr(0.0)
                    );
                    pr.w = (float)m["w"].asDouble().unwrapOr(0.0);
                    pr.h = (float)m["h"].asDouble().unwrapOr(0.0);
                    pr.icon = (int)m["icon"].asInt().unwrapOr(1);
                    pr.c1 = ccColor3B{
                        (GLubyte)m["r1"].asInt().unwrapOr(255), (GLubyte)m["g1"].asInt().unwrapOr(255),
                        (GLubyte)m["b1"].asInt().unwrapOr(255)
                    };
                    pr.c2 = ccColor3B{
                        (GLubyte)m["r2"].asInt().unwrapOr(255), (GLubyte)m["g2"].asInt().unwrapOr(255),
                        (GLubyte)m["b2"].asInt().unwrapOr(255)
                    };
                    pr.sel = splitIds(m["sel"].asString().unwrapOr(""));
                    np[cid] = std::move(pr);
                }
            }
            peers = std::move(np);
            this->redrawPeers();
        });
    }

    void sendMsg(matjson::Value const& msg) {
        if (!active) return;
        matjson::Value body;
        body["room"] = room;
        body["client"] = clientId;
        body["msg"] = msg;
        outbox.push_back(std::move(body));
        this->pump();
    }

    void pump() {
        if (sending || outbox.empty() || !active) return;
        sending = true;
        auto body = outbox.front();
        async::spawn(
            web::WebRequest().bodyJSON(body).post(this->baseUrl() + "/send"),
            [this](web::WebResponse res) {
                sending = false;
                if (!active) return;
                if (res.ok() || ++attempts >= 4) {
                    if (!res.ok()) log::warn("Collab send gave up: {}", res.code());
                    attempts = 0;
                    if (!outbox.empty()) outbox.pop_front();
                }
                this->pump();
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

    // Send level settings, colors and every object in the editor to the room.
    void sendWholeLevel() {
        auto editor = LevelEditorLayer::get();
        if (!editor || !active || !editor->m_objects) return;

        this->sendSettings(editor, true);

        std::vector<std::string> ids;
        std::string data;
        std::unordered_map<std::string, int> sentCount;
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
            auto str = withSemicolon(obj->getSaveString(editor));
            sentCount[str]++;
            data += str;
            total++;
            if (ids.size() >= 150) flush();
        }
        flush();

        // Safety net: anything the level string has that we did not send yet
        int extra = 0;
        auto full = editor->getLevelString();
        auto headerEnd = full.find(';');
        if (headerEnd != std::string::npos && full.rfind("H4sI", 0) != 0) {
            std::string extraData;
            std::vector<std::string> noIds;
            size_t pos = headerEnd + 1;
            while (pos < full.size()) {
                auto next = full.find(';', pos);
                if (next == std::string::npos) break;
                auto piece = full.substr(pos, next - pos + 1);
                pos = next + 1;
                if (piece.size() < 2) continue;
                auto it = sentCount.find(piece);
                if (it != sentCount.end() && it->second > 0) {
                    it->second--;
                } else {
                    extraData += piece;
                    extra++;
                    if (extra % 150 == 0) {
                        this->sendAdd(noIds, extraData);
                        extraData.clear();
                    }
                }
            }
            if (!extraData.empty()) this->sendAdd(noIds, extraData);
        }

        Notification::create(
            fmt::format("Sent {} objects{}", total + extra, extra ? fmt::format(" ({} extra)", extra) : ""),
            NotificationIcon::Success
        )->show();
    }

    // full = take the header from the level string (exactly what gets saved)
    void sendSettings(LevelEditorLayer* editor, bool full = false) {
        if (!editor || !editor->m_levelSettings || !editor->m_level) return;
        std::string header = editor->m_levelSettings->getSaveString();
        if (full) {
            auto lvl = editor->getLevelString();
            auto end = lvl.find(';');
            if (end != std::string::npos && lvl.rfind("H4sI", 0) != 0) {
                auto h = lvl.substr(0, end + 1);
                if (h.find("kS38") != std::string::npos) header = h;
            }
        }
        matjson::Value m;
        m["type"] = "settings";
        m["header"] = header;
        m["song"] = (int)editor->m_level->m_songID;
        m["track"] = (int)editor->m_level->m_audioTrack;
        m["songs"] = std::string(editor->m_level->m_songIDs);
        m["sfx"] = std::string(editor->m_level->m_sfxIDs);
        this->sendMsg(m);
        lastSettings = settingsSnapshot(editor);
        if (full) {
            Notification::create(
                fmt::format("Sent settings + {} color channels", channelCount(headerValue(header, "kS38"))),
                NotificationIcon::Info
            )->show();
        }
    }

    void applySettings(LevelEditorLayer* editor, matjson::Value const& msg) {
        if (!editor || !editor->m_levelSettings || !editor->m_level) return;
        int colorChannels = 0;
        auto header = msg["header"].asString().unwrapOr("");
        if (!header.empty()) {
            // set only the values that are really in the header
            auto kv = parseHeader(header);
            auto st = editor->m_levelSettings;
            auto setBool = [&](char const* key, bool& field) {
                auto it = kv.find(key);
                if (it != kv.end() && !it->second.empty()) field = it->second != "0";
            };
            auto setInt = [&](char const* key, int& field) {
                auto it = kv.find(key);
                if (it != kv.end() && !it->second.empty()) field = std::atoi(it->second.c_str());
            };
            auto setFloat = [&](char const* key, float& field) {
                auto it = kv.find(key);
                if (it != kv.end() && !it->second.empty()) field = std::strtof(it->second.c_str(), nullptr);
            };
            int speed = (int)st->m_startSpeed;
            setInt("kA4", speed);
            st->m_startSpeed = (Speed)speed;
            setInt("kA2", st->m_startMode);
            setBool("kA3", st->m_startMini);
            setBool("kA8", st->m_startDual);
            setBool("kA63", st->m_mirrorMode);
            setBool("kA29", st->m_rotateGameplay);
            setBool("kA10", st->m_twoPlayerMode);
            setBool("kA22", st->m_platformerMode);
            setFloat("kA13", st->m_songOffset);
            setBool("kA15", st->m_fadeIn);
            setBool("kA16", st->m_fadeOut);
            setBool("kA46", st->m_dontReset);
            setInt("kA6", st->m_backgroundIndex);
            setInt("kA7", st->m_groundIndex);
            setInt("kA18", st->m_fontIndex);
            setInt("kA25", st->m_middleGroundIndex);
            setBool("kA9", st->m_startsWithStartPos);
            setBool("kA11", st->m_isFlipped);
            setBool("kA20", st->m_reverseGameplay);
            setInt("kA17", st->m_groundLineIndex);
            setBool("kA43", st->m_noTimePenalty);
            setBool("kA35", st->m_resetCamera);
            setInt("kA36", st->m_spawnGroup);
            // color channels
            auto colors = headerValue(header, "kS38");
            colorChannels = channelCount(colors);
            if (!colors.empty()) {
                auto live = editor->m_effectManager;
                auto fromSettings = editor->m_levelSettings->m_effectManager;
                if (live) live->setupFromString(colors);
                if (fromSettings && fromSettings != live) fromSettings->setupFromString(colors);
            }
        }
        editor->m_level->m_songID = (int)msg["song"].asInt().unwrapOr(editor->m_level->m_songID);
        editor->m_level->m_audioTrack = (int)msg["track"].asInt().unwrapOr(editor->m_level->m_audioTrack);
        editor->m_level->m_songIDs = msg["songs"].asString().unwrapOr(editor->m_level->m_songIDs);
        editor->m_level->m_sfxIDs = msg["sfx"].asString().unwrapOr(editor->m_level->m_sfxIDs);

        editor->updateLevelColors();
        if (editor->m_effectManager) editor->m_effectManager->processColors();
        if (editor->m_objects) editor->updateObjectColors(editor->m_objects);

        lastSettings = settingsSnapshot(editor);
        Notification::create(
            fmt::format("Settings synced, {} color channels (reopen editor if background looks old)", colorChannels),
            NotificationIcon::Info
        )->show();
    }

    // send level settings/colors when they change (about every second)
    int settingsTick = 0;
    void checkSettings() {
        if (++settingsTick % 3 != 0) return;
        auto editor = LevelEditorLayer::get();
        if (!active || !editor) return;
        auto snap = settingsSnapshot(editor);
        if (snap.empty() || snap == lastSettings) return;
        this->sendSettings(editor);
    }

    // tell the others where I am looking and what I have selected
    void checkPresence() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer || !editor->m_editorUI) return;
        auto layer = editor->m_objectLayer;
        auto ui = editor->m_editorUI;
        auto win = CCDirector::get()->getWinSize();
        float sc = layer->getScale();
        if (sc < 0.01f) sc = 1.f;
        float x = (win.width / 2 - layer->getPositionX()) / sc;
        float y = (win.height / 2 - layer->getPositionY()) / sc;
        float vw = win.width / sc;
        float vh = win.height / sc;

        std::vector<std::string> sel;
        auto addSel = [&](GameObject* obj) {
            if (!obj || sel.size() >= 200) return;
            auto it = byObj.find(obj);
            if (it != byObj.end()) sel.push_back(it->second);
        };
        if (ui->m_selectedObjects) {
            for (auto obj : CCArrayExt<GameObject*>(ui->m_selectedObjects)) addSel(obj);
        }
        addSel(ui->m_selectedObject);

        auto key = fmt::format("{}|{}|{}|{}", joinIds(sel), (int)(x / 3), (int)(y / 3), (int)(vw / 6));
        ++presenceTick;
        if (key == lastPresenceKey && presenceTick % 10 != 0) return; // heartbeat every ~3s
        if (presenceBusy) return;
        lastPresenceKey = key;
        presenceBusy = true;

        matjson::Value msg;
        msg["type"] = "presence";
        auto gm = GameManager::get();
        auto c1 = gm->colorForIdx(gm->getPlayerColor());
        auto c2 = gm->colorForIdx(gm->getPlayerColor2());
        msg["name"] = myName();
        msg["icon"] = (int)gm->getPlayerFrame();
        msg["r1"] = (int)c1.r; msg["g1"] = (int)c1.g; msg["b1"] = (int)c1.b;
        msg["r2"] = (int)c2.r; msg["g2"] = (int)c2.g; msg["b2"] = (int)c2.b;
        msg["x"] = (double)x;
        msg["y"] = (double)y;
        msg["w"] = (double)vw;
        msg["h"] = (double)vh;
        msg["sel"] = joinIds(sel);
        matjson::Value body;
        body["room"] = room;
        body["client"] = clientId;
        body["msg"] = msg;
        async::spawn(
            web::WebRequest().bodyJSON(body).post(this->baseUrl() + "/send"),
            [this](web::WebResponse) { presenceBusy = false; }
        );
    }

    // draw other people's selections, their screen area and their icon inside the editor
    void redrawPeers() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer) return;
        auto layer = editor->m_objectLayer;
        if (!overlay || overlay->getParent() != layer) {
            overlay = CCDrawNode::create();
            layer->addChild(overlay, 9999);
            labels.clear();
            icons.clear();
            iconIds.clear();
        }
        overlay->clear();

        for (auto it = labels.begin(); it != labels.end();) {
            if (!peers.contains(it->first)) {
                if (it->second) it->second->removeFromParent();
                it = labels.erase(it);
            }
            else ++it;
        }
        for (auto it = icons.begin(); it != icons.end();) {
            if (!peers.contains(it->first)) {
                if (it->second) it->second->removeFromParent();
                iconIds.erase(it->first);
                it = icons.erase(it);
            }
            else ++it;
        }
        if (peers.empty()) return;

        // objects that really exist right now (protects against stale pointers)
        std::unordered_set<GameObject*> live;
        bool needLive = false;
        for (auto const& [cid, pr] : peers) {
            if (!pr.sel.empty()) needLive = true;
        }
        if (needLive && editor->m_objects) {
            for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) live.insert(obj);
        }

        for (auto const& [cid, pr] : peers) {
            // each person is drawn in their own player color
            ccColor4F col = {pr.c1.r / 255.f, pr.c1.g / 255.f, pr.c1.b / 255.f, 1.f};
            ccColor4F fill = {col.r * 0.18f, col.g * 0.18f, col.b * 0.18f, 0.18f}; // premultiplied

            for (auto const& oid : pr.sel) {
                auto it = byId.find(oid);
                if (it == byId.end() || !live.contains(it->second)) continue;
                auto r = it->second->boundingBox();
                CCPoint pts[4] = {
                    ccp(r.getMinX() - 2, r.getMinY() - 2), ccp(r.getMaxX() + 2, r.getMinY() - 2),
                    ccp(r.getMaxX() + 2, r.getMaxY() + 2), ccp(r.getMinX() - 2, r.getMaxY() + 2)
                };
                overlay->drawPolygon(pts, 4, fill, 1.5f, col);
            }

            if (!pr.hasView) continue;
            CCPoint c = pr.view;

            // their screen area (shrinks/grows when they zoom)
            if (pr.w > 1.f && pr.h > 1.f) {
                float hw = pr.w / 2, hh = pr.h / 2;
                CCPoint rect[4] = {
                    ccp(c.x - hw, c.y - hh), ccp(c.x + hw, c.y - hh),
                    ccp(c.x + hw, c.y + hh), ccp(c.x - hw, c.y + hh)
                };
                ccColor4F white = {1.f, 1.f, 1.f, 1.f};
                ccColor4F none = {0.f, 0.f, 0.f, 0.f};
                float line = 1.5f / std::max(layer->getScale(), 0.1f); // same thickness at any zoom
                overlay->drawPolygon(rect, 4, none, line, white);
            }

            // their player icon at the center, 80% visible
            auto& ic = icons[cid];
            if (!ic || iconIds[cid] != pr.icon) {
                if (ic) ic->removeFromParent();
                ic = SimplePlayer::create(pr.icon);
                iconIds[cid] = pr.icon;
                ic->setCascadeOpacityEnabled(true);
                layer->addChild(ic, 10000);
            }
            ic->setColor(pr.c1);
            ic->setSecondColor(pr.c2);
            ic->setOpacity(204);
            ic->setPosition(c);

            // their name, top-left of their screen area
            auto& lbl = labels[cid];
            if (!lbl) {
                lbl = CCLabelBMFont::create(pr.name.c_str(), "bigFont.fnt");
                lbl->setAnchorPoint(ccp(0.f, 1.f));
                layer->addChild(lbl, 10001);
            }
            lbl->setString(pr.name.c_str());
            lbl->setScale(0.35f * std::max(1.f, pr.w / 600.f));
            if (pr.w > 1.f && pr.h > 1.f) {
                lbl->setPosition(ccp(c.x - pr.w / 2 + 6.f, c.y + pr.h / 2 - 6.f));
            } else {
                lbl->setPosition(ccp(c.x + 12.f, c.y + 24.f));
            }
        }
    }

    // far-away people: icon + distance in blocks at the edge of my screen, pointing at them
    void updateHud() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer) return;
        if ((int)editor->m_playbackMode != 0) return;
        auto scene = CCDirector::get()->getRunningScene();
        if (!scene) return;
        auto layer = editor->m_objectLayer;

        if (!hud || hud->getParent() != scene) {
            hud = CCNode::create();
            scene->addChild(hud, 9000);
            hudItems.clear();
        }
        for (auto it = hudItems.begin(); it != hudItems.end();) {
            if (!peers.contains(it->first)) {
                if (it->second.root) it->second.root->removeFromParent();
                it = hudItems.erase(it);
            }
            else ++it;
        }

        auto win = CCDirector::get()->getWinSize();
        float sc = std::max(layer->getScale(), 0.01f);
        CCPoint myCenter = ccp(
            (win.width / 2 - layer->getPositionX()) / sc,
            (win.height / 2 - layer->getPositionY()) / sc
        );

        // area of the screen where the editor buttons are not
        const float mL = 50.f, mR = 60.f, mT = 40.f, mB = 95.f;
        CCPoint rc = ccp((mL + win.width - mR) / 2, (mB + win.height - mT) / 2);
        float hx = (win.width - mR - mL) / 2;
        float hy = (win.height - mT - mB) / 2;

        for (auto const& [cid, pr] : peers) {
            if (!pr.hasView) continue;
            auto& item = hudItems[cid];
            auto sp = layer->convertToWorldSpace(pr.view); // where they are on my screen

            bool visible = sp.x > mL && sp.x < win.width - mR && sp.y > mB && sp.y < win.height - mT;
            if (visible) { // they are on my screen: the normal icon/area is shown instead
                if (item.root) item.root->setVisible(false);
                continue;
            }

            if (!item.root) {
                item.root = CCNode::create();
                item.arrow = CCDrawNode::create();
                item.root->addChild(item.arrow, 0);
                item.label = CCLabelBMFont::create("0", "bigFont.fnt");
                item.label->setScale(0.4f);
                item.label->setPosition(ccp(0.f, -22.f));
                item.root->addChild(item.label, 2);
                hud->addChild(item.root);
            }
            if (!item.icon || item.iconId != pr.icon) {
                if (item.icon) item.icon->removeFromParent();
                item.icon = SimplePlayer::create(pr.icon);
                item.iconId = pr.icon;
                item.icon->setCascadeOpacityEnabled(true);
                item.icon->setScale(0.55f);
                item.root->addChild(item.icon, 1);
            }
            item.icon->setColor(pr.c1);
            item.icon->setSecondColor(pr.c2);
            item.icon->setOpacity(204);
            item.root->setVisible(true);

            // stick to the edge, in their direction
            CCPoint d = sp - rc;
            float tx = std::fabs(d.x) > 0.001f ? hx / std::fabs(d.x) : 1e9f;
            float ty = std::fabs(d.y) > 0.001f ? hy / std::fabs(d.y) : 1e9f;
            float t = std::min(1.f, std::min(tx, ty));
            item.root->setPosition(rc + d * t);

            // distance in blocks (1 block = 30 units)
            float dist = std::hypot(pr.view.x - myCenter.x, pr.view.y - myCenter.y) / 30.f;
            item.label->setString(fmt::format("{}", (int)dist).c_str());

            // small arrow pointing at them
            float len = std::hypot(d.x, d.y);
            if (len > 0.001f) {
                CCPoint dir = ccp(d.x / len, d.y / len);
                CCPoint nrm = ccp(-dir.y, dir.x);
                CCPoint base = dir * 17.f;
                CCPoint tri[3] = {base + dir * 8.f, base + nrm * 5.f, base - nrm * 5.f};
                item.arrow->clear();
                item.arrow->drawPolygon(tri, 3, ccc4f(1.f, 1.f, 1.f, 0.9f), 0.f, ccc4f(0.f, 0.f, 0.f, 0.f));
            }
        }
    }

    // After undo/redo: compare the whole editor with what we know and send the differences
    void reconcile() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objects) return;

        std::unordered_set<GameObject*> present;
        std::vector<std::string> updIds;
        std::string updData;
        std::vector<std::string> ids;
        std::string data;
        auto flush = [&] {
            if (!ids.empty()) {
                this->sendAdd(ids, data);
                ids.clear();
                data.clear();
            }
        };
        for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) {
            if (!obj) continue;
            present.insert(obj);
            auto it = byObj.find(obj);
            auto str = withSemicolon(obj->getSaveString(editor));
            if (it == byObj.end()) {
                auto id = this->newId();
                this->track(obj, id);
                ids.push_back(id);
                data += str;
                if (ids.size() >= 150) flush();
            }
            else if (lastSent[it->second] != str) {
                updIds.push_back(it->second);
                updData += str;
                lastSent[it->second] = str;
                pending.erase(it->second);
            }
        }
        flush();
        if (!updIds.empty()) this->sendUpdBatch(updIds, updData);

        for (auto it = byObj.begin(); it != byObj.end();) {
            if (!present.contains(it->first)) {
                auto id = it->second;
                this->sendDel(id);
                byId.erase(id);
                lastSent.erase(id);
                pending.erase(id);
                it = byObj.erase(it);
            }
            else ++it;
        }
    }

    void sendUpd(std::string const& id, std::string const& data) {
        matjson::Value m;
        m["type"] = "upd";
        m["ids"] = id;
        m["data"] = data;
        this->sendMsg(m);
    }

    // many edited objects in as few messages as possible (data = one string per id, in order)
    void sendUpdBatch(std::vector<std::string> const& ids, std::string const& data) {
        std::vector<std::string> chunkIds;
        std::string chunkData;
        size_t pos = 0;
        for (size_t i = 0; i < ids.size(); i++) {
            auto semi = data.find(';', pos);
            if (semi == std::string::npos) break;
            chunkData += data.substr(pos, semi - pos + 1);
            pos = semi + 1;
            chunkIds.push_back(ids[i]);
            if (chunkIds.size() >= 200) {
                this->sendUpd(joinIds(chunkIds), chunkData);
                chunkIds.clear();
                chunkData.clear();
            }
        }
        if (!chunkIds.empty()) this->sendUpd(joinIds(chunkIds), chunkData);
    }

    // Detect edits (move/rotate/scale/color/group/trigger settings) on selected
    // objects. An edit is sent once it stops changing for one tick, so dragging
    // doesn't flood the server.
    void checkEdits() {
        if (auto ed = LevelEditorLayer::get()) {
            if ((int)ed->m_playbackMode != 0) { // preview running: colors/objects move by themselves
                baselineSettings = true;
                return;
            }
            if (baselineSettings) {
                lastSettings = settingsSnapshot(ed);
                baselineSettings = false;
            }
        }
        this->checkSettings();
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_editorUI || !editor->m_objects) return;
        auto ui = editor->m_editorUI;

        this->checkPresence();
        this->redrawPeers();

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

        std::vector<std::string> mvIds;
        std::string mvPos;
        std::vector<std::string> updIds;
        std::string updData;
        bool mvOk = outbox.size() < 4; // don't pile up moves while the network is slow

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
            // only the position changed (dragging): send it live
            if (stripPos(cur) == stripPos(last)) {
                if (!mvOk) continue;
                auto pos = obj->getPosition();
                mvIds.push_back(id);
                mvPos += fmt::format("{:.3f},{:.3f};", pos.x, pos.y);
                last = cur;
                pending.erase(id);
                continue;
            }
            auto p = pending.find(id);
            if (p != pending.end() && p->second == cur) {
                updIds.push_back(id);
                updData += cur;
                last = cur;
                pending.erase(id);
            } else {
                pending[id] = cur;
            }
        }

        if (!updIds.empty()) this->sendUpdBatch(updIds, updData);

        if (!mvIds.empty()) {
            matjson::Value m;
            m["type"] = "mv";
            m["ids"] = joinIds(mvIds);
            m["pos"] = mvPos;
            this->sendMsg(m);
        }
    }

    void onMessage(matjson::Value const& msg) {
        auto type = msg["type"].asString().unwrapOr("");
        auto editor = LevelEditorLayer::get();

        if (type == "ping") {
            auto text = msg["text"].asString().unwrapOr("hello");
            Notification::create("Friend: " + text, NotificationIcon::Info)->show();
        }
        else if (type == "settings" && editor) {
            this->applySettings(editor, msg);
        }
        else if (type == "add" && editor) {
            auto ids = splitIds(msg["ids"].asString().unwrapOr(""));
            auto data = msg["data"].asString().unwrapOr("");
            if (data.empty()) return;

            applying = true;
            auto created = editor->createObjectsFromString(data, true, true);
            applying = false;

            size_t expected = std::count(data.begin(), data.end(), ';');
            if (!created || created->count() < expected) {
                Notification::create(
                    fmt::format("Received only {} of {} objects", created ? created->count() : 0, expected),
                    NotificationIcon::Warning
                )->show();
            }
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
        else if (type == "mv" && editor && editor->m_editorUI) {
            auto ids = splitIds(msg["ids"].asString().unwrapOr(""));
            auto posStr = msg["pos"].asString().unwrapOr("");
            std::vector<CCPoint> targets;
            size_t pos = 0;
            while (pos < posStr.size()) {
                auto semi = posStr.find(';', pos);
                if (semi == std::string::npos) break;
                auto part = posStr.substr(pos, semi - pos);
                pos = semi + 1;
                auto comma = part.find(',');
                if (comma == std::string::npos) continue;
                targets.push_back(CCPoint(std::strtof(part.c_str(), nullptr),
                                          std::strtof(part.c_str() + comma + 1, nullptr)));
            }
            for (size_t i = 0; i < ids.size() && i < targets.size(); i++) {
                auto it = byId.find(ids[i]);
                if (it == byId.end()) continue;
                auto obj = it->second;
                if (!editor->m_objects || !editor->m_objects->containsObject(obj)) continue;
                auto delta = targets[i] - obj->getPosition();
                if (std::fabs(delta.x) < 0.01f && std::fabs(delta.y) < 0.01f) continue;
                applying = true;
                editor->m_editorUI->moveObject(obj, delta);
                applying = false;
                lastSent[ids[i]] = withSemicolon(obj->getSaveString(editor));
                pending.erase(ids[i]);
            }
        }
        else if (type == "upd" && editor) {
            auto ids = splitIds(msg["ids"].asString().unwrapOr(""));
            auto data = msg["data"].asString().unwrapOr("");
            if (ids.empty() || data.empty()) return;

            applying = true;
            // replace the old versions of the objects with the edited ones, all at once
            for (auto const& id : ids) {
                auto it = byId.find(id);
                if (it == byId.end()) continue;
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

            if (created) {
                size_t i = 0;
                for (auto obj : CCArrayExt<GameObject*>(created)) {
                    if (i < ids.size() && obj) {
                        this->track(obj, ids[i]);
                        pending.erase(ids[i]);
                    }
                    i++;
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
    int mySession = 0;

    static CollabPoller* create() {
        auto ret = new CollabPoller();
        if (ret->init()) {
            ret->autorelease();
            ret->schedule(schedule_selector(CollabPoller::tick), 0.4f);
            ret->schedule(schedule_selector(CollabPoller::editTick), 0.3f);
            ret->schedule(schedule_selector(CollabPoller::hudTick), 0.05f);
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

    void hudTick(float) {
        CollabClient::get().updateHud();
    }

    // Going to a playtest only pauses this node, the session continues afterwards.
    // The session ends only when the editor scene is really gone.
    ~CollabPoller() override {
        auto& c = CollabClient::get();
        if (c.session == mySession) c.stop();
    }
};

void CollabClient::start(std::string const& code) {
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene) return;
    if (auto old = scene->getChildByID("collab-poller"_spr)) {
        old->removeFromParent(); // calls stop()
    }

    ++session;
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
    outbox.clear();
    sending = false;
    attempts = 0;
    settingsTick = 0;
    lastSettings = settingsSnapshot(LevelEditorLayer::get());
    active = true;

    std::random_device rd;
    clientId = fmt::format("{:08x}", rd());

    auto poller = CollabPoller::create();
    poller->mySession = session;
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

    void undoLastAction() {
        LevelEditorLayer::undoLastAction();
        auto& c = CollabClient::get();
        if (c.active && !c.applying) c.reconcile();
    }

    void redoLastAction() {
        LevelEditorLayer::redoLastAction();
        auto& c = CollabClient::get();
        if (c.active && !c.applying) c.reconcile();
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
