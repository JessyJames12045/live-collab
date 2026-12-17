#include <Geode/Geode.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/EditorUI.hpp>
#include <Geode/utils/web.hpp>
#include <Geode/utils/async.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/ui/ScrollLayer.hpp>
#include <Geode/utils/permission.hpp>
#include <Geode/utils/base64.hpp>
#include <Geode/ui/Notification.hpp>
#include <random>
#include <unordered_map>
#include <deque>
#include <unordered_set>
#include <cmath>
#include <chrono>
#include "join_icon.hpp"
#include <Geode/modify/LevelBrowserLayer.hpp>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <fmod.hpp>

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

static std::vector<unsigned char> decodeBase64(std::string const& in) {
    std::vector<unsigned char> out;
    int val = 0, bits = -8;
    for (unsigned char c : in) {
        int d;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+') d = 62;
        else if (c == '/') d = 63;
        else continue;
        val = (val << 6) + d;
        bits += 6;
        if (bits >= 0) {
            out.push_back((unsigned char)((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

// The Join Collab picture comes from inside the mod, so it can never be "missing".
static CCSprite* makeJoinIcon() {
    static CCTexture2D* tex = nullptr;
    if (!tex) {
        auto bytes = decodeBase64(JOIN_ICON_B64);
        auto img = new CCImage();
        if (img->initWithImageData(bytes.data(), (int)bytes.size())) {
            auto t = new CCTexture2D();
            if (t->initWithImage(img)) tex = t; // kept for the whole game session
            else t->release();
        }
        img->release();
    }
    return tex ? CCSprite::createWithTexture(tex) : nullptr;
}

// the code a friend typed in "My Levels"; the editor joins it as soon as it opens
static std::string g_pendingJoinCode;

static std::string toUpper(std::string str) {
    for (auto& c : str) c = (char)std::toupper((unsigned char)c);
    return str;
}

static std::string makeRoomCode() {
    static const char* alphabet = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"; // no 0/O/1/I
    std::random_device rd;
    std::string code;
    for (int i = 0; i < 6; i++) code += alphabet[rd() % 32];
    return code;
}

static double nowMs() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

static int64_t epochMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

static std::vector<std::string> splitChar(std::string const& str, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : str) {
        if (c == sep) { out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    out.push_back(cur);
    return out;
}

// "mode,x,y,rot,flags,scale,anim"
static bool parsePlayer(std::string const& str, int& mode, float& x, float& y, float& rot,
                        int& flags, float& scale, std::string& anim) {
    auto p = splitChar(str, ',');
    if (p.size() < 7) return false;
    mode = std::atoi(p[0].c_str());
    x = std::strtof(p[1].c_str(), nullptr);
    y = std::strtof(p[2].c_str(), nullptr);
    rot = std::strtof(p[3].c_str(), nullptr);
    flags = std::atoi(p[4].c_str());
    scale = std::strtof(p[5].c_str(), nullptr);
    anim = p[6];
    return true;
}

// one player (cube/ship/ball/ufo/wave/robot/spider/swing) as text
static std::string playerSample(PlayerObject* p) {
    int mode = 0;
    if (p->m_isShip) mode = 1;
    else if (p->m_isBall) mode = 2;
    else if (p->m_isBird) mode = 3;
    else if (p->m_isDart) mode = 4;
    else if (p->m_isRobot) mode = 5;
    else if (p->m_isSpider) mode = 6;
    else if (p->m_isSwing) mode = 7;
    float rot = p->getRotation();
    if (p->m_mainLayer) rot += p->m_mainLayer->getRotation();
    int flags = (p->m_isUpsideDown ? 1 : 0) | (p->m_isOnGround ? 2 : 0);
    float scale = p->m_vehicleSize > 0.05f ? p->m_vehicleSize : 1.f;
    std::string anim = "-";
    if (mode == 5 || mode == 6) {
        anim = std::string(p->m_currentRobotAnimation);
        if (anim.empty()) anim = "-";
    }
    return fmt::format("{},{:.1f},{:.1f},{:.1f},{},{:.2f},{}", mode, p->getPositionX(), p->getPositionY(), rot, flags, scale, anim);
}

// true while the level settings or the song picker are open
static bool settingsPopupOpen() {
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene || !scene->getChildren()) return false;
    for (auto child : CCArrayExt<CCNode*>(scene->getChildren())) {
        if (!child) continue;
        if (typeinfo_cast<LevelSettingsLayer*>(child)) return true;
        if (typeinfo_cast<CustomSongLayer*>(child)) return true;
    }
    return false;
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
    return out;
}

// ---------------------------------------------------------------
// CollabClient: relay server over HTTP polling + object syncing
// ---------------------------------------------------------------
// Download-song flow (asks, shows a loading screen, then complete / failed + retry)
void askDownloadSong(int sid, std::string name, std::string artist, std::function<void()> onDone = nullptr);
// Twitch-style live feed (chat, joins, leaves, playtests). Returns false if the feed is not on screen.
bool feedPush(std::string const& name, ccColor3B nameColor, std::string const& text, ccColor3B textColor);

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

    // ---- group chat
    struct ChatMsg {
        std::string name;
        std::string text;
        int icon = 1;
        ccColor3B c1 = {255, 255, 255};
        ccColor3B c2 = {255, 255, 255};
        bool mine = false;
        std::vector<uint8_t> pcm; // voice message: 16 kHz mono 16-bit
        float dur = 0.f;
        int idx = 0;              // position in chatLog
        std::string cid;          // who sent it (client id) + its number: used for "Seen"
        int n = 0;
        int64_t ts = 0;           // when it was sent (ms since 1970, sender's clock)
        std::string replyName;    // the message this one answers
        std::string replyText;
    };
    std::vector<ChatMsg> chatLog;
    int chatCounter = 0;
    std::map<std::string, int> seenBy;              // friend -> highest number of MY messages they saw
    std::unordered_map<std::string, int> seenSent;  // sender id -> highest number I told them I saw
    void onSeenChanged(); // defined after the chat window class

    void resetChat() {
        chatLog.clear();
        seenBy.clear();
        seenSent.clear();
        chatCounter = 0;
    }

    std::vector<std::string> readersOf(int n) const {
        std::vector<std::string> out;
        for (auto const& [name, upto] : seenBy) {
            if (upto >= n) out.push_back(name);
        }
        return out;
    }

    // tell the others which of their messages I have now read
    void sendSeenIfNeeded() {
        if (!active) return;
        std::map<std::string, int> top;
        for (auto const& m : chatLog) {
            if (m.mine || m.cid.empty()) continue;
            top[m.cid] = std::max(top[m.cid], m.n);
        }
        bool changed = false;
        std::string enc;
        for (auto const& [cid, n] : top) {
            if (seenSent[cid] < n) changed = true;
            if (!enc.empty()) enc += ",";
            enc += cid + ":" + std::to_string(n);
        }
        if (!changed) return;
        for (auto const& [cid, n] : top) seenSent[cid] = n;
        matjson::Value m;
        m["type"] = "chatseen";
        m["name"] = myName();
        m["seen"] = enc;
        this->sendMsg(m);
    }
    void pushChat(ChatMsg m); // defined after the chat window class

    ChatMsg makeMyChat(std::string const& replyName = "", std::string const& replyText = "") {
        auto gm = GameManager::get();
        ChatMsg cm;
        cm.name = myName();
        cm.icon = (int)gm->getPlayerFrame();
        cm.c1 = gm->colorForIdx(gm->getPlayerColor());
        cm.c2 = gm->colorForIdx(gm->getPlayerColor2());
        cm.mine = true;
        cm.idx = (int)chatLog.size();
        cm.cid = clientId;
        cm.n = ++chatCounter;
        cm.ts = epochMs();
        cm.replyName = replyName;
        cm.replyText = replyText;
        return cm;
    }

    matjson::Value chatJson(ChatMsg const& cm) {
        matjson::Value m;
        m["type"] = "chat";
        m["name"] = cm.name;
        m["text"] = cm.text;
        m["icon"] = cm.icon;
        m["r1"] = (int)cm.c1.r; m["g1"] = (int)cm.c1.g; m["b1"] = (int)cm.c1.b;
        m["r2"] = (int)cm.c2.r; m["g2"] = (int)cm.c2.g; m["b2"] = (int)cm.c2.b;
        m["cid"] = cm.cid;
        m["n"] = cm.n;
        m["ts"] = (double)cm.ts;
        if (!cm.replyName.empty() || !cm.replyText.empty()) {
            m["rname"] = cm.replyName;
            m["rtext"] = cm.replyText;
        }
        return m;
    }

    void sendChat(std::string const& text, std::string const& replyName = "", std::string const& replyText = "") {
        if (!active || text.empty()) return;
        auto cm = this->makeMyChat(replyName, replyText);
        cm.text = text;
        this->sendMsg(this->chatJson(cm));
        chatLog.push_back(std::move(cm));
    }

    void sendVoice(std::vector<uint8_t> const& pcm, std::string const& replyName = "", std::string const& replyText = "") {
        if (!active || pcm.empty()) return;
        auto cm = this->makeMyChat(replyName, replyText);
        cm.pcm = pcm;
        cm.dur = pcm.size() / 32000.f;
        auto m = this->chatJson(cm);
        m["dur"] = (double)cm.dur;
        m["audio"] = geode::utils::base64::encode(
            std::span<uint8_t const>(pcm.data(), pcm.size()), geode::utils::base64::Base64Variant::Normal
        );
        this->sendMsg(m);
        chatLog.push_back(std::move(cm));
        Notification::create("Sending voice message...", NotificationIcon::Loading)->show();
    }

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
        bool playing = false;
        std::vector<int> modeIcons = {1, 1, 1, 1, 1, 1, 1, 1}; // cube ship ball ufo wave robot spider swing
    };
    std::unordered_map<std::string, Peer> peers;
    Ref<CCDrawNode> overlay;
    std::unordered_map<std::string, Ref<CCLabelBMFont>> labels;
    std::unordered_map<std::string, Ref<SimplePlayer>> icons;
    std::unordered_map<std::string, int> iconIds;
    // smooth display of other people's screen area (updated every frame)
    struct ViewState { CCPoint pos = {0.f, 0.f}; float w = 0.f, h = 0.f; bool init = false; };
    std::unordered_map<std::string, ViewState> views;
    Ref<CCDrawNode> viewOverlay;
    // where other people are dragging objects to (the objects glide there)
    std::unordered_map<std::string, CCPoint> moveTargets;
    // show touches
    struct TouchPt { int id = 0; float x = 0, y = 0; };
    struct TouchSample { double t = 0; std::vector<TouchPt> pts; };
    struct TouchGhost {
        std::deque<TouchSample> q;
        double offset = 0;
        bool synced = false;
        double lastArrival = 0;
    };
    std::unordered_map<std::string, TouchGhost> touchGhosts;
    Ref<CCDrawNode> touchOverlay;
    std::map<int, CCPoint> touchesDown; // my own fingers (screen coordinates)
    std::vector<std::string> outTouches;
    bool touchSendBusy = false;
    bool touchWasActive = false;
    double lastTouchSampleT = 0, lastTouchSendT = 0;
    bool presenceBusy = false;
    double pollStartMs = 0, playStartMs = 0;
    double pingMs = -1;                // smoothed round-trip time to the server
    Ref<CCLabelBMFont> pingLabel;
    std::unordered_set<GameObject*> baseline; // objects that were in the level before the session started
    int scanTick = 0;
    int pollTight = 0, playTight = 0;
    int presenceTick = 0;
    std::string lastPresenceKey;
    int session = 0;

    // ---- who is here / leaving
    bool isHost = false;        // I made the room with "New room"
    bool kickShown = false;
    bool historyMode = false;   // true while old messages (from before I joined) are replayed
    bool firstPollDone = false;
    void hostLeft(std::string const& name);

    // ---- joining a level with a code
    bool autoSendLevel = false; // host: send the whole level as soon as the room is open
    bool joining = false, joinGotFirst = false, joinConnected = false, joinSettingsDone = false;
    int joinIdle = 0, joinObjTotal = 0, joinObjDone = 0, joinSong = 0;
    std::string joinSongName, joinSongArtist;
    std::deque<matjson::Value> joinQueue;
    int joinTrack = 0;
    std::string joinSongIDs, joinSfxIDs;
    void startJoin(std::string const& code);

    // ---- live view of someone else's playtest
    struct Sample {
        double t = 0;
        int mode = 0, flags = 0;
        float x = 0, y = 0, rot = 0, scale = 1;
        std::string anim;
        bool hasP2 = false;
        int mode2 = 0, flags2 = 0;
        float x2 = 0, y2 = 0, rot2 = 0, scale2 = 1;
        std::string anim2;
    };
    struct FxParticle {
        CCPoint pos = {0.f, 0.f};
        CCPoint vel = {0.f, 0.f};
        float life = 0.f, maxLife = 1.f, size = 3.f;
        ccColor3B col = {255, 255, 255};
    };
    struct Ghost {
        std::deque<Sample> q;
        double offset = 0;
        bool synced = false;
        double lastArrival = 0;
        Ref<SimplePlayer> p1, p2;
        Ref<SimplePlayer> in1, in2; // the cube inside a ship
        int mode1 = -1, mode2 = -1;
        std::string anim1, anim2;
        std::string cand1, cand2; // robot/spider leg animation that is about to start
        int candCnt1 = 0, candCnt2 = 0;
        Ref<CCLabelBMFont> label;
        // particles and wave trail
        Ref<CCDrawNode> fx;
        std::vector<FxParticle> parts;
        std::deque<std::pair<double, CCPoint>> trail;
        CCPoint lastPos = {0.f, 0.f};
        bool hadLast = false;
        bool lastGround = true;
    };
    std::unordered_map<std::string, Ghost> ghosts;
    int64_t playSeq = -1;
    bool playPollBusy = false;
    // my own playtest, sent to the others
    bool amPlaying = false;
    bool playSendBusy = false;
    double lastSampleT = 0, lastPlaySendT = 0;
    std::vector<std::string> outSamples;

    bool baselineSettings = false;
    matjson::Value pendingSettings;
    bool hasPendingSettings = false;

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
        if (active && !room.empty()) {
            matjson::Value bye;
            bye["type"] = "leave";
            bye["cid"] = clientId;
            bye["name"] = myName();
            bye["host"] = isHost;
            bye["reason"] = isHost ? "The host left the editor." : "left the editor";
            matjson::Value body;
            body["room"] = room;
            body["client"] = clientId;
            body["msg"] = bye;
            async::spawn(
                web::WebRequest().bodyJSON(body).post(this->baseUrl() + "/send"),
                [](web::WebResponse) {}
            );
        }
        active = false;
        busy = false;
        byId.clear();
        byObj.clear();
        lastSent.clear();
        pending.clear();
        outbox.clear();
        sending = false;
        peers.clear();
        this->resetChat();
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
        hasPendingSettings = false;
        if (pingLabel) pingLabel->removeFromParent();
        pingLabel = nullptr;
        pingMs = -1;
        baseline.clear();
        for (auto& [k, g] : ghosts) {
            if (g.p1) g.p1->removeFromParent();
            if (g.p2) g.p2->removeFromParent();
            if (g.in1) g.in1->removeFromParent();
            if (g.in2) g.in2->removeFromParent();
            if (g.fx) g.fx->removeFromParent();
            if (g.label) g.label->removeFromParent();
        }
        joining = false;
        joinQueue.clear();
        ghosts.clear();
        views.clear();
        moveTargets.clear();
        touchGhosts.clear();
        touchesDown.clear();
        outTouches.clear();
        touchSendBusy = false;
        touchWasActive = false;
        if (viewOverlay) viewOverlay->removeFromParent();
        viewOverlay = nullptr;
        if (touchOverlay) touchOverlay->removeFromParent();
        touchOverlay = nullptr;
        playSeq = -1;
        playPollBusy = false;
        playSendBusy = false;
        amPlaying = false;
        outSamples.clear();
    }

    void poll() {
        if (!active || busy) return;
        busy = true;
        auto url = fmt::format(
            "{}/poll?room={}&client={}&since={}&wait=1", // the server answers as soon as something happens
            baseUrl(), room, clientId, lastSeq
        );
        pollStartMs = nowMs();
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
                joinConnected = true;
                Notification::create("Collab connected!", NotificationIcon::Success)->show();
                if (autoSendLevel) { // the host just made a room: put the level in it
                    autoSendLevel = false;
                    this->sendWholeLevel();
                }
            }

            bool history = !firstPollDone; // the first answer is the old history of the room
            historyMode = history;
            auto msgs = value["msgs"];
            if (msgs.isArray()) {
                for (size_t i = 0; i < msgs.size(); i++) {
                    if (joining) joinQueue.push_back(msgs[i]["msg"]); // applied one by one with a progress screen
                    else this->onMessage(msgs[i]["msg"]);
                }
            }
            historyMode = false;
            firstPollDone = true;
            if (joining) joinGotFirst = true;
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
                    pr.playing = m["playing"].asBool().unwrapOr(false);
                    auto iconList = splitIds(m["icons"].asString().unwrapOr(""));
                    if (iconList.size() >= 8) {
                        for (size_t k = 0; k < 8; k++) pr.modeIcons[k] = std::atoi(iconList[k].c_str());
                    }
                    np[cid] = std::move(pr);
                }
            }
            // live notices: joined / left / playtest
            if (!history) {
                for (auto const& [cid, pr] : np) {
                    auto old = peers.find(cid);
                    if (old == peers.end()) {
                        feedPush("", {255, 255, 255}, pr.name + " joined the editor", {120, 255, 140});
                    }
                    else if (pr.playing && !old->second.playing) {
                        feedPush("", {255, 255, 255}, pr.name + " started a playtest", {110, 220, 255});
                    }
                    else if (!pr.playing && old->second.playing) {
                        feedPush("", {255, 255, 255}, pr.name + " ended the playtest", {170, 190, 210});
                    }
                }
                for (auto const& [cid, pr] : peers) {
                    if (!np.contains(cid)) {
                        feedPush("", {255, 255, 255}, pr.name + " left the editor", {255, 170, 80});
                    }
                }
            }
            peers = std::move(np);
            bool anyPlaying = false;
            for (auto const& [c, pr] : peers) {
                if (pr.playing) anyPlaying = true;
            }
            // start listening to live data from "now" on, so old samples are never replayed
            if (playSeq < 0) playSeq = (int64_t)value["pseq"].asInt().unwrapOr(-1);
            this->redrawPeers();

            // ask again right away (no waiting for a timer): this is what makes it feel live
            double el = nowMs() - pollStartMs;
            pollTight = el < 40.0 ? pollTight + 1 : 0;
            if (pollTight < 6) this->poll();
        });
    }

    void sendMsg(matjson::Value const& msg) {
        if (!active) return;

        // Placing/deleting/editing many things quickly: while a message is on its way,
        // the waiting ones of the same kind are merged into ONE message, so the
        // other phone never falls behind.
        auto type = msg["type"].asString().unwrapOr("");
        if (type == "add" || type == "del" || type == "upd") {
            size_t firstFree = sending ? 1 : 0; // the first one is already being sent
            if (outbox.size() > firstFree) {
                auto& last = outbox.back()["msg"];
                auto oldIds = last["ids"].asString().unwrapOr("");
                auto newIds = msg["ids"].asString().unwrapOr("");
                if (last["type"].asString().unwrapOr("") == type && !oldIds.empty() && !newIds.empty() &&
                    splitIds(oldIds).size() + splitIds(newIds).size() <= 250) {
                    last["ids"] = oldIds + "," + newIds;
                    if (type != "del") {
                        last["data"] = last["data"].asString().unwrapOr("") + msg["data"].asString().unwrapOr("");
                    }
                    return;
                }
            }
        }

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
        if (full) { // the song is only sent when you press "Send my level"
            m["song"] = (int)editor->m_level->m_songID;
            m["track"] = (int)editor->m_level->m_audioTrack;
            m["songs"] = std::string(editor->m_level->m_songIDs);
            m["sfx"] = std::string(editor->m_level->m_sfxIDs);
            m["lname"] = std::string(editor->m_level->m_levelName);
            m["objs"] = (int)(editor->m_objects ? editor->m_objects->count() : 0);
            int sid = editor->m_level->m_songID;
            if (sid > 0) {
                if (auto si = MusicDownloadManager::sharedState()->getSongInfoObject(sid)) {
                    m["sname"] = std::string(si->m_songName);
                    m["sartist"] = std::string(si->m_artistName);
                }
            }
        }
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
        if (msg.contains("song") && !joining) { // while joining, the song is applied after the download question
            int sid = (int)msg["song"].asInt().unwrapOr(0);
            if (sid <= 0 || MusicDownloadManager::sharedState()->isSongDownloaded(sid)) {
                editor->m_level->m_songID = sid;
                editor->m_level->m_audioTrack = (int)msg["track"].asInt().unwrapOr(editor->m_level->m_audioTrack);
                editor->m_level->m_songIDs = msg["songs"].asString().unwrapOr(editor->m_level->m_songIDs);
                editor->m_level->m_sfxIDs = msg["sfx"].asString().unwrapOr(editor->m_level->m_sfxIDs);
            }
            else { // another server / not downloaded: do not touch the song (this could crash the song menu)
                feedPush("", {255, 255, 255}, fmt::format("Host song {} is not downloaded here: kept your song", sid), {255, 170, 80});
            }
        }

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
        auto editor = LevelEditorLayer::get();
        if (!active || !editor) return;
        if (settingsPopupOpen()) return; // never touch settings while the settings/song popup is open
        if (hasPendingSettings) {
            hasPendingSettings = false;
            this->applySettings(editor, pendingSettings);
            return;
        }
        if (++settingsTick % 3 != 0) return;
        auto snap = settingsSnapshot(editor);
        if (snap.empty() || snap == lastSettings) return;
        this->sendSettings(editor);
    }

    void onRtt(double ms) {
        pingMs = pingMs < 0 ? ms : pingMs * 0.6 + ms * 0.4;
    }

    // "45 ms" at the bottom right (above Rotate in the editor, in the corner while playtesting)
    void updatePing() {
        auto scene = CCDirector::get()->getRunningScene();
        if (!active || !scene || pingMs < 0) {
            if (pingLabel) pingLabel->setVisible(false);
            return;
        }
        if (!pingLabel || pingLabel->getParent() != scene) {
            if (pingLabel) pingLabel->removeFromParent();
            pingLabel = CCLabelBMFont::create("", "bigFont.fnt");
            pingLabel->setScale(0.35f);
            scene->addChild(pingLabel, 9600);
        }
        auto win = CCDirector::get()->getWinSize();
        int ms = (int)pingMs;
        pingLabel->setString(fmt::format("{} ms", ms).c_str());
        ccColor3B col = {255, 90, 90};
        if (ms < 80) col = {110, 255, 120};
        else if (ms < 160) col = {255, 235, 90};
        else if (ms < 300) col = {255, 160, 60};
        pingLabel->setColor(col);
        pingLabel->setOpacity(220);
        pingLabel->setVisible(true);
        pingLabel->setPosition(amPlaying ? ccp(win.width - 40.f, 14.f) : ccp(win.width - 42.f, 100.f));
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

        auto key = fmt::format("{}|{}|{}|{}|{}", joinIds(sel), (int)(x / 3), (int)(y / 3), (int)(vw / 6), amPlaying);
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
        msg["playing"] = amPlaying;
        msg["icons"] = fmt::format(
            "{},{},{},{},{},{},{},{}", gm->getPlayerFrame(), gm->getPlayerShip(), gm->getPlayerBall(),
            gm->getPlayerBird(), gm->getPlayerDart(), gm->getPlayerRobot(), gm->getPlayerSpider(),
            gm->getPlayerSwing()
        );
        msg["sel"] = joinIds(sel);
        matjson::Value body;
        body["room"] = room;
        body["client"] = clientId;
        body["msg"] = msg;
        double sentAt = nowMs();
        async::spawn(
            web::WebRequest().bodyJSON(body).post(this->baseUrl() + "/send"),
            [this, sentAt](web::WebResponse res) {
                presenceBusy = false;
                if (res.ok()) this->onRtt(nowMs() - sentAt); // measures the speed to the server
            }
        );
    }

    // draw other people's selections, their screen area and their icon inside the editor
    // makes sure the drawing layers exist on the current editor layer (old ones are removed first)
    void ensureOverlays(CCNode* layer) {
        bool ok = overlay && overlay->getParent() == layer && viewOverlay && viewOverlay->getParent() == layer &&
                  touchOverlay && touchOverlay->getParent() == layer;
        if (ok) return;
        if (overlay) overlay->removeFromParent();
        if (viewOverlay) viewOverlay->removeFromParent();
        if (touchOverlay) touchOverlay->removeFromParent();
        for (auto& [k, l] : labels) {
            if (l) l->removeFromParent();
        }
        for (auto& [k, ic] : icons) {
            if (ic) ic->removeFromParent();
        }
        labels.clear();
        icons.clear();
        iconIds.clear();
        overlay = CCDrawNode::create();
        layer->addChild(overlay, 9999);
        viewOverlay = CCDrawNode::create();
        layer->addChild(viewOverlay, 9999);
        touchOverlay = CCDrawNode::create();
        layer->addChild(touchOverlay, 10002);
    }

    CCPoint shownView(std::string const& cid, Peer const& pr) {
        auto it = views.find(cid);
        return (it != views.end() && it->second.init) ? it->second.pos : pr.view;
    }

    // other people's selections (a few times per second)
    void redrawPeers() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer) return;
        auto layer = editor->m_objectLayer;
        this->ensureOverlays(layer);
        overlay->clear();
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
        }
    }

    // every frame: other people's screen area, icon and name. They glide instead of jumping,
    // and they are hidden while that person is playtesting (only their playing icon shows then).
    void drawPeerViews(float dt) {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer) return;
        auto layer = editor->m_objectLayer;
        this->ensureOverlays(layer);
        viewOverlay->clear();

        for (auto it = views.begin(); it != views.end();) {
            if (!peers.contains(it->first)) it = views.erase(it);
            else ++it;
        }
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

        float k = 1.f - std::exp(-dt * 8.f);
        for (auto const& [cid, pr] : peers) {
            if (!pr.hasView) continue;
            auto& v = views[cid];
            if (!v.init || std::fabs(pr.view.x - v.pos.x) > 6000.f || std::fabs(pr.view.y - v.pos.y) > 6000.f) {
                v.pos = pr.view; v.w = pr.w; v.h = pr.h; v.init = true;
            }
            else {
                v.pos.x += (pr.view.x - v.pos.x) * k;
                v.pos.y += (pr.view.y - v.pos.y) * k;
                v.w += (pr.w - v.w) * k;
                v.h += (pr.h - v.h) * k;
            }

            // while they playtest, show only their playing icon (with its name), not their screen
            if (pr.playing) {
                auto ic = icons.find(cid);
                if (ic != icons.end() && ic->second) ic->second->setVisible(false);
                auto lb = labels.find(cid);
                if (lb != labels.end() && lb->second) lb->second->setVisible(false);
                continue;
            }
            CCPoint c = v.pos;

            // their screen area (shrinks/grows when they zoom): white outline only
            if (v.w > 1.f && v.h > 1.f) {
                float hw = v.w / 2, hh = v.h / 2;
                CCPoint rect[4] = {
                    ccp(c.x - hw, c.y - hh), ccp(c.x + hw, c.y - hh),
                    ccp(c.x + hw, c.y + hh), ccp(c.x - hw, c.y + hh)
                };
                ccColor4F white = {1.f, 1.f, 1.f, 1.f};
                ccColor4F none = {0.f, 0.f, 0.f, 0.f};
                float line = 1.5f / std::max(layer->getScale(), 0.1f); // same thickness at any zoom
                viewOverlay->drawPolygon(rect, 4, none, line, white);
            }

            // their player icon at the center, 80% visible
            auto& ic = icons[cid];
            if (!ic || iconIds[cid] != pr.icon) {
                if (ic) ic->removeFromParent();
                ic = SimplePlayer::create(pr.icon);
                iconIds[cid] = pr.icon;
                ic->setCascadeOpacityEnabled(true);
                layer->addChild(ic, 10000);
                ic->setColor(pr.c1);
                ic->setSecondColor(pr.c2);
                ic->setOpacity(204);
            }
            ic->setVisible(true);
            ic->setPosition(c);

            // their name, top-left of their screen area
            auto& lbl = labels[cid];
            if (!lbl) {
                lbl = CCLabelBMFont::create(pr.name.c_str(), "bigFont.fnt");
                lbl->setAnchorPoint(ccp(0.f, 1.f));
                layer->addChild(lbl, 10001);
            }
            lbl->setVisible(true);
            lbl->setString(pr.name.c_str());
            lbl->setScale(0.35f * std::max(1.f, v.w / 600.f));
            if (v.w > 1.f && v.h > 1.f) {
                lbl->setPosition(ccp(c.x - v.w / 2 + 6.f, c.y + v.h / 2 - 6.f));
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
            CCPoint pv = this->shownView(cid, pr);
            auto sp = layer->convertToWorldSpace(pv); // where they are on my screen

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
            float dist = std::hypot(pv.x - myCenter.x, pv.y - myCenter.y) / 30.f;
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

    // ---------- my own playtest -> the others ----------
    void samplePlayers() {
        auto editor = LevelEditorLayer::get();
        bool playing = active && editor && editor->m_player1 && (int)editor->m_playbackMode != 0;
        amPlaying = playing;
        if (!playing) {
            outSamples.clear();
            return;
        }
        double t = nowMs();
        if (t - lastSampleT >= 30.0) { // about 33 times per second
            lastSampleT = t;
            std::string smp = fmt::format("{:.0f},", t) + playerSample(editor->m_player1);
            if (editor->m_gameState.m_isDualMode && editor->m_player2) {
                smp += "~" + playerSample(editor->m_player2);
            }
            outSamples.push_back(std::move(smp));
            if (outSamples.size() > 300) outSamples.erase(outSamples.begin(), outSamples.begin() + 100);
        }
        if (t - lastPlaySendT >= 70.0 && !playSendBusy && !outSamples.empty()) {
            lastPlaySendT = t;
            std::string data;
            for (size_t i = 0; i < outSamples.size(); i++) {
                if (i) data += "|";
                data += outSamples[i];
            }
            outSamples.clear();
            matjson::Value msg;
            msg["type"] = "play";
            msg["data"] = data;
            matjson::Value body;
            body["room"] = room;
            body["client"] = clientId;
            body["msg"] = msg;
            playSendBusy = true;
            async::spawn(
                web::WebRequest().bodyJSON(body).post(this->baseUrl() + "/send"),
                [this](web::WebResponse) { playSendBusy = false; }
            );
        }
    }

    // ---------- show touches ----------
    static bool touchBlockedByUi() {
        auto scene = CCDirector::get()->getRunningScene();
        if (!scene || !scene->getChildren()) return false;
        for (auto child : CCArrayExt<CCNode*>(scene->getChildren())) {
            if (!child) continue;
            if (typeinfo_cast<FLAlertLayer*>(child) || typeinfo_cast<EditorPauseLayer*>(child)) return true;
        }
        return false;
    }

    // my fingers -> the others (about 30 times per second while touching)
    void sampleTouches() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer) {
            outTouches.clear();
            return;
        }
        auto layer = editor->m_objectLayer;
        bool anyDown = !touchesDown.empty() && !amPlaying && !touchBlockedByUi();
        double t = nowMs();
        if ((anyDown || touchWasActive) && t - lastTouchSampleT >= 30.0) {
            lastTouchSampleT = t;
            std::string smp = fmt::format("{:.0f}", t);
            if (anyDown) {
                for (auto const& [id, loc] : touchesDown) {
                    auto p = layer->convertToNodeSpace(loc); // where it is in the level
                    smp += fmt::format(";{},{:.1f},{:.1f}", id, p.x, p.y);
                }
            }
            outTouches.push_back(std::move(smp)); // an empty sample tells the others the finger lifted
            touchWasActive = anyDown;
            if (outTouches.size() > 300) outTouches.erase(outTouches.begin(), outTouches.begin() + 100);
        }
        if (t - lastTouchSendT >= 70.0 && !touchSendBusy && !outTouches.empty()) {
            lastTouchSendT = t;
            std::string data;
            for (size_t i = 0; i < outTouches.size(); i++) {
                if (i) data += "|";
                data += outTouches[i];
            }
            outTouches.clear();
            matjson::Value msg;
            msg["type"] = "touch";
            msg["data"] = data;
            matjson::Value body;
            body["room"] = room;
            body["client"] = clientId;
            body["msg"] = msg;
            touchSendBusy = true;
            async::spawn(
                web::WebRequest().bodyJSON(body).post(this->baseUrl() + "/send"),
                [this](web::WebResponse) { touchSendBusy = false; }
            );
        }
    }

    void ingestTouch(std::string const& cid, std::string const& data) {
        auto& g = touchGhosts[cid];
        for (auto const& str : splitChar(data, '|')) {
            auto parts = splitChar(str, ';');
            if (parts.empty() || parts[0].empty()) continue;
            TouchSample ts;
            ts.t = std::strtod(parts[0].c_str(), nullptr);
            for (size_t i = 1; i < parts.size(); i++) {
                auto f = splitChar(parts[i], ',');
                if (f.size() < 3) continue;
                TouchPt tp;
                tp.id = std::atoi(f[0].c_str());
                tp.x = std::strtof(f[1].c_str(), nullptr);
                tp.y = std::strtof(f[2].c_str(), nullptr);
                ts.pts.push_back(tp);
            }
            if (!g.q.empty() && ts.t <= g.q.back().t) continue;
            g.q.push_back(std::move(ts));
        }
        while (g.q.size() > 300) g.q.pop_front();
        g.lastArrival = nowMs();
    }

    // every frame: draw where the others touch, in their icon color
    void updateTouches() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer) return;
        auto layer = editor->m_objectLayer;
        this->ensureOverlays(layer);
        touchOverlay->clear();
        double now = nowMs();
        float sc = std::max(layer->getScale(), 0.1f);

        for (auto it = touchGhosts.begin(); it != touchGhosts.end();) {
            auto pit = peers.find(it->first);
            if (pit == peers.end()) { it = touchGhosts.erase(it); continue; }
            auto& g = it->second;
            auto const& pr = pit->second;
            if (pr.playing || g.q.empty() || now - g.lastArrival > 800.0) {
                g.synced = false;
                if (pr.playing) g.q.clear();
                ++it;
                continue;
            }
            double target = g.q.back().t - 100.0; // a little behind, so it moves smoothly
            if (!g.synced) { g.offset = now - target; g.synced = true; }
            else g.offset += ((now - target) - g.offset) * 0.03;
            double rt = now - g.offset;
            while (g.q.size() >= 3 && g.q[1].t <= rt) g.q.pop_front();
            auto const& a = g.q[0];
            TouchSample const* b = g.q.size() > 1 ? &g.q[1] : nullptr;
            float u = 0.f;
            if (b && b->t > a.t) u = (float)std::min(1.0, std::max(0.0, (rt - a.t) / (b->t - a.t)));

            ccColor4F in = {pr.c1.r / 255.f * 0.6f, pr.c1.g / 255.f * 0.6f, pr.c1.b / 255.f * 0.6f, 0.6f}; // premultiplied
            ccColor4F out = {pr.c1.r / 255.f * 0.25f, pr.c1.g / 255.f * 0.25f, pr.c1.b / 255.f * 0.25f, 0.25f};
            for (auto const& pt : a.pts) {
                float x = pt.x, y = pt.y;
                if (b) {
                    for (auto const& q : b->pts) {
                        if (q.id == pt.id) { x = pt.x + (q.x - pt.x) * u; y = pt.y + (q.y - pt.y) * u; break; }
                    }
                }
                touchOverlay->drawDot(ccp(x, y), 24.f / sc, out);
                touchOverlay->drawDot(ccp(x, y), 14.f / sc, in);
            }
            ++it;
        }
    }

    // other people's drags: objects glide to where they were moved
    void updateMoves(float dt) {
        if (moveTargets.empty()) return;
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_editorUI) return;
        if ((int)editor->m_playbackMode != 0) { moveTargets.clear(); return; }
        float k = 1.f - std::exp(-dt * 14.f);
        for (auto it = moveTargets.begin(); it != moveTargets.end();) {
            auto oit = byId.find(it->first);
            if (oit == byId.end()) { it = moveTargets.erase(it); continue; }
            auto obj = oit->second;
            CCPoint delta = it->second - obj->getPosition();
            bool done = std::fabs(delta.x) < 0.2f && std::fabs(delta.y) < 0.2f;
            CCPoint step = done ? delta : delta * k;
            applying = true;
            editor->m_editorUI->moveObject(obj, step);
            applying = false;
            if (done) {
                lastSent[it->first] = withSemicolon(obj->getSaveString(editor));
                it = moveTargets.erase(it);
            }
            else ++it;
        }
    }

    // ---------- someone else's playtest -> me ----------
    void ingestPlay(std::string const& cid, std::string const& data) {
        auto& g = ghosts[cid];
        for (auto const& str : splitChar(data, '|')) {
            auto comma = str.find(',');
            if (str.empty() || comma == std::string::npos) continue;
            Sample sm;
            sm.t = std::strtod(str.c_str(), nullptr);
            auto players = splitChar(str.substr(comma + 1), '~');
            if (players.empty()) continue;
            if (!parsePlayer(players[0], sm.mode, sm.x, sm.y, sm.rot, sm.flags, sm.scale, sm.anim)) continue;
            if (players.size() > 1) {
                sm.hasP2 = parsePlayer(players[1], sm.mode2, sm.x2, sm.y2, sm.rot2, sm.flags2, sm.scale2, sm.anim2);
            }
            if (!g.q.empty() && sm.t <= g.q.back().t) continue;
            g.q.push_back(std::move(sm));
        }
        while (g.q.size() > 500) g.q.pop_front();
        g.lastArrival = nowMs();
    }

    void pollPlay() {
        if (!active || playPollBusy || playSeq < 0) return;
        playPollBusy = true;
        auto url = fmt::format("{}/play?room={}&client={}&since={}&wait=1", baseUrl(), room, clientId, playSeq);
        playStartMs = nowMs();
        async::spawn(web::WebRequest().get(url), [this](web::WebResponse res) {
            playPollBusy = false;
            if (!active || !res.ok()) return;
            auto json = res.json();
            if (json.isErr()) return;
            auto value = json.unwrap();
            auto arr = value["play"];
            if (arr.isArray()) {
                for (size_t i = 0; i < arr.size(); i++) {
                    auto cid = arr[i]["client"].asString().unwrapOr("");
                    auto dat = arr[i]["data"].asString().unwrapOr("");
                    if (arr[i]["kind"].asString().unwrapOr("play") == "touch") this->ingestTouch(cid, dat);
                    else this->ingestPlay(cid, dat);
                }
            }
            playSeq = (int64_t)value["seq"].asInt().unwrapOr(playSeq);
            double el = nowMs() - playStartMs;
            playTight = el < 40.0 ? playTight + 1 : 0;
            if (playTight < 6) this->pollPlay();
        });
    }

    static float frand(float lo, float hi) {
        return lo + (hi - lo) * ((float)std::rand() / (float)RAND_MAX);
    }

    // show one remote player with the right icon, rotation and animation
    void showGhostPlayer(
        Ref<SimplePlayer>& sp, Ref<SimplePlayer>& inner, int& curMode, std::string& curAnim,
        std::string& cand, int& candCnt, Peer const& pr, CCNode* layer,
        int mode, float x, float y, float rot, int flags, float scale, std::string const& anim,
        float vx, float vy
    ) {
        if (mode < 0 || mode > 7) mode = 0;
        int iconId = pr.modeIcons[mode];
        if (!sp) {
            sp = SimplePlayer::create(iconId);
            sp->setCascadeOpacityEnabled(true);
            layer->addChild(sp, 9998);
            curMode = -1;
        }
        if (curMode != mode) { // the mode changes exactly when the player's own mode changes
            sp->updatePlayerFrame(iconId, (IconType)mode);
            sp->setColor(pr.c1);
            sp->setSecondColor(pr.c2);
            sp->setOpacity(204);
            curMode = mode;
            curAnim.clear();
            cand.clear();
            candCnt = 0;
        }
        bool flip = (flags & 1) && (mode == 1 || mode == 3 || mode == 5 || mode == 6 || mode == 7);

        // robot and spider legs: use the animation of the real player, or work it out from the movement
        if (mode == 5 || mode == 6) {
            std::string want = anim;
            if (mode == 6 || want == "-") {
                bool ground = (flags & 2) != 0;
                float up = (flags & 1) ? -vy : vy;
                if (ground) want = std::fabs(vx) > 25.f ? "run" : "idle01";
                else want = up > 0.f ? "jump_loop" : "fall_loop";
            }
            if (want == cand) ++candCnt;
            else { cand = want; candCnt = 1; }
            if (candCnt >= 3 && want != curAnim) { // stable for 3 frames: start it
                GJRobotSprite* spr = mode == 5 ? sp->m_robotSprite : sp->m_spiderSprite;
                if (spr) {
                    if (mode == 5) spr->tweenToAnimation(want, 0.1f);
                    else spr->runAnimation(want);
                }
                curAnim = want;
            }
        }

        // ship: the cube sits inside the ship
        if (mode == 1) {
            if (!inner) {
                inner = SimplePlayer::create(pr.modeIcons[0]);
                inner->setCascadeOpacityEnabled(true);
                inner->setColor(pr.c1);
                inner->setSecondColor(pr.c2);
                inner->setOpacity(204);
                layer->addChild(inner, 9997); // behind the ship, so it shows through the dome
            }
            float rad = rot * 3.14159265f / 180.f;
            float d = 5.5f * 0.9f * scale * (flip ? -1.f : 1.f);
            inner->setScale(0.5f * scale);
            inner->setPosition(ccp(x + std::sin(rad) * d, y + std::cos(rad) * d));
            inner->setRotation(rot);
            inner->setVisible(true);
        }
        else if (inner) inner->setVisible(false);

        sp->setScaleX(0.9f * scale);
        sp->setScaleY(0.9f * scale * (flip ? -1.f : 1.f));
        sp->setPosition(ccp(x, y));
        sp->setRotation(rot);
        sp->setVisible(true);
    }

    // simple particles for the ghost: ship flame, ground dust, jump puff, wave trail
    void updateGhostFx(
        Ghost& g, CCNode* layer, Peer const& pr, int mode, float x, float y, float rot,
        int flags, float scale, float vx, float dt
    ) {
        if (!g.fx || g.fx->getParent() != layer) {
            if (g.fx) g.fx->removeFromParent();
            g.fx = CCDrawNode::create();
            layer->addChild(g.fx, 9997);
        }
        g.fx->clear();
        float rad = rot * 3.14159265f / 180.f;
        CCPoint fwd = ccp(std::cos(rad), -std::sin(rad)); // the way the nose points
        bool ground = (flags & 2) != 0;
        bool upside = (flags & 1) != 0;
        double now = nowMs();
        float s = scale;

        auto spawn = [&](CCPoint pos, CCPoint vel, float life, float size, ccColor3B col) {
            FxParticle p;
            p.pos = pos; p.vel = vel; p.life = p.maxLife = life; p.size = size; p.col = col;
            g.parts.push_back(p);
        };

        if (mode == 1 || mode == 7) { // ship / swing: flame at the back
            for (int i = 0; i < 2; i++) {
                spawn(
                    ccp(x, y) - fwd * (14.f * s) + ccp(frand(-1.5f, 1.5f), frand(-3.f, 1.f)),
                    fwd * frand(-70.f, -35.f) + ccp(frand(-10.f, 10.f), frand(-10.f, 10.f)),
                    frand(0.25f, 0.45f), frand(2.5f, 4.f) * s,
                    mode == 1 ? ccColor3B{255, 170, 50} : ccColor3B{90, 200, 255}
                );
            }
        }
        if (mode == 3 && std::rand() % 3 == 0) { // ufo: little sparks below
            spawn(ccp(x + frand(-6.f, 6.f), y - 8.f * s), ccp(frand(-10.f, 10.f), frand(-40.f, -15.f)),
                  frand(0.25f, 0.4f), 2.5f * s, ccColor3B{170, 230, 255});
        }
        if (mode == 4) { // wave: a line trail in the player's color
            g.trail.push_back({now, ccp(x, y)});
            while (!g.trail.empty() && now - g.trail.front().first > 450.0) g.trail.pop_front();
            for (size_t i = 1; i < g.trail.size(); i++) {
                float a = 1.f - (float)((now - g.trail[i].first) / 450.0);
                ccColor4F col = {pr.c1.r / 255.f * a, pr.c1.g / 255.f * a, pr.c1.b / 255.f * a, a};
                g.fx->drawSegment(g.trail[i - 1].second, g.trail[i].second, 2.5f * s, col);
            }
        }
        else g.trail.clear();

        if (mode == 0 || mode == 2 || mode == 5 || mode == 6) { // cube, ball, robot, spider
            float sgn = upside ? -1.f : 1.f;
            if (ground && std::fabs(vx) > 40.f && std::rand() % 3 == 0) { // dust behind the feet
                spawn(ccp(x - 8.f * s, y - 12.f * s * sgn), ccp(frand(-25.f, -5.f), sgn * frand(8.f, 28.f)),
                      frand(0.25f, 0.4f), 2.4f * s, ccColor3B{225, 225, 225});
            }
            if (g.lastGround && !ground) { // took off: a small puff
                for (int i = 0; i < 5; i++) {
                    spawn(ccp(x + frand(-6.f, 6.f), y - 12.f * s * sgn), ccp(frand(-35.f, 35.f), sgn * frand(5.f, 30.f)),
                          frand(0.25f, 0.4f), 2.6f * s, ccColor3B{235, 235, 235});
                }
            }
        }
        g.lastGround = ground;

        for (size_t i = 0; i < g.parts.size();) {
            auto& p = g.parts[i];
            p.life -= dt;
            if (p.life <= 0.f) {
                g.parts.erase(g.parts.begin() + i);
                continue;
            }
            p.pos = p.pos + p.vel * dt;
            float a = p.life / p.maxLife;
            ccColor4F col = {p.col.r / 255.f * a, p.col.g / 255.f * a, p.col.b / 255.f * a, a}; // premultiplied
            g.fx->drawDot(p.pos, p.size * (0.4f + 0.6f * a), col);
            ++i;
        }
        if (g.parts.size() > 120) g.parts.erase(g.parts.begin(), g.parts.begin() + (g.parts.size() - 120));
    }

    // runs every frame: smooth, slightly delayed playback of what the other person's player did
    void updateGhosts(float dt) {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objectLayer) return;
        auto layer = editor->m_objectLayer;
        double now = nowMs();

        for (auto it = ghosts.begin(); it != ghosts.end();) {
            auto& g = it->second;
            auto pit = peers.find(it->first);
            bool stale = pit == peers.end() || g.q.empty() || now - g.lastArrival > 1500.0;
            if (stale) {
                if (g.p1) g.p1->setVisible(false);
                if (g.p2) g.p2->setVisible(false);
                if (g.in1) g.in1->setVisible(false);
                if (g.in2) g.in2->setVisible(false);
                if (g.label) g.label->setVisible(false);
                if (g.fx) g.fx->clear();
                g.parts.clear();
                g.trail.clear();
                g.hadLast = false;
                g.q.clear();
                g.synced = false;
                if (pit == peers.end()) {
                    if (g.p1) g.p1->removeFromParent();
                    if (g.p2) g.p2->removeFromParent();
                    if (g.in1) g.in1->removeFromParent();
                    if (g.in2) g.in2->removeFromParent();
                    if (g.fx) g.fx->removeFromParent();
                    if (g.label) g.label->removeFromParent();
                    it = ghosts.erase(it);
                    continue;
                }
                ++it;
                continue;
            }

            // clock: play things back about 250 ms behind the newest data
            double target = g.q.back().t - 160.0;
            if (!g.synced) {
                g.offset = now - target;
                g.synced = true;
            }
            else g.offset += ((now - target) - g.offset) * 0.02;
            double rt = now - g.offset;

            while (g.q.size() >= 3 && g.q[1].t <= rt) g.q.pop_front();
            auto const& a = g.q[0];
            Sample const* b = g.q.size() > 1 ? &g.q[1] : nullptr;
            float u = 0.f;
            if (b && b->t > a.t) u = (float)std::min(1.0, std::max(0.0, (rt - a.t) / (b->t - a.t)));

            auto lerpAngle = [](float from, float to, float k) {
                float d = to - from;
                while (d > 180.f) d -= 360.f;
                while (d < -180.f) d += 360.f;
                return from + d * k;
            };
            // do not glide across a big jump (respawn, teleport)
            bool jump = b && (std::fabs(b->x - a.x) > 250.f || std::fabs(b->y - a.y) > 250.f);
            float k = jump ? 0.f : u;
            float x = b ? a.x + (b->x - a.x) * k : a.x;
            float y = b ? a.y + (b->y - a.y) * k : a.y;
            float r = b ? lerpAngle(a.rot, b->rot, k) : a.rot;

            float vx = 0.f, vy = 0.f; // how fast it moves (units per second)
            if (g.hadLast && dt > 0.0001f) {
                vx = (x - g.lastPos.x) / dt;
                vy = (y - g.lastPos.y) / dt;
            }
            this->showGhostPlayer(
                g.p1, g.in1, g.mode1, g.anim1, g.cand1, g.candCnt1, pit->second, layer,
                a.mode, x, y, r, a.flags, a.scale, a.anim, vx, vy
            );
            this->updateGhostFx(g, layer, pit->second, a.mode, x, y, r, a.flags, a.scale, vx, dt);
            g.lastPos = ccp(x, y);
            g.hadLast = true;

            if (a.hasP2) {
                float x2 = a.x2, y2 = a.y2, r2 = a.rot2;
                if (b && b->hasP2 && !jump) {
                    x2 = a.x2 + (b->x2 - a.x2) * k;
                    y2 = a.y2 + (b->y2 - a.y2) * k;
                    r2 = lerpAngle(a.rot2, b->rot2, k);
                }
                this->showGhostPlayer(
                    g.p2, g.in2, g.mode2, g.anim2, g.cand2, g.candCnt2, pit->second, layer,
                    a.mode2, x2, y2, r2, a.flags2, a.scale2, a.anim2, vx, vy
                );
            }
            else if (g.p2) {
                g.p2->setVisible(false);
            }

            // name above the player
            if (!g.label) {
                g.label = CCLabelBMFont::create(pit->second.name.c_str(), "bigFont.fnt");
                g.label->setScale(0.3f);
                layer->addChild(g.label, 9999);
            }
            g.label->setVisible(true);
            g.label->setString(pit->second.name.c_str());
            g.label->setPosition(ccp(x, y + 28.f));
            ++it;
        }
    }

    // Objects created by other mods (drawing mods, etc.) do not go through the normal hooks.
    // Every ~0.6 s new objects are found and sent; every ~2.4 s removed ones are found too.
    void scanObjects() {
        auto editor = LevelEditorLayer::get();
        if (!active || !editor || !editor->m_objects || applying || joining) return;
        if ((int)editor->m_playbackMode != 0) return;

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
            if (!obj || byObj.contains(obj) || baseline.contains(obj)) continue;
            auto id = this->newId();
            this->track(obj, id);
            ids.push_back(id);
            data += withSemicolon(obj->getSaveString(editor));
            if (ids.size() >= 150) flush();
        }
        flush();

        if (scanTick % 16 == 0) { // objects that vanished without the delete hook seeing it
            std::unordered_set<GameObject*> present;
            for (auto obj : CCArrayExt<GameObject*>(editor->m_objects)) present.insert(obj);
            for (auto it = byObj.begin(); it != byObj.end();) {
                if (!present.contains(it->first)) {
                    auto id = it->second;
                    this->sendDel(id);
                    byId.erase(id);
                    lastSent.erase(id);
                    pending.erase(id);
                    moveTargets.erase(id);
                    it = byObj.erase(it);
                }
                else ++it;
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

        this->redrawPeers();
        if (++scanTick % 4 == 0) this->scanObjects();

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

    // while joining: apply the host's messages one per frame so the loading screen can show progress
    // the host's song is only written into the level when it really exists here
    void applyJoinSong(int sid) {
        auto editor = LevelEditorLayer::get();
        if (!editor || !editor->m_level) return;
        editor->m_level->m_songID = sid;
        editor->m_level->m_audioTrack = joinTrack;
        editor->m_level->m_songIDs = joinSongIDs;
        editor->m_level->m_sfxIDs = joinSfxIDs;
    }

    void finishJoin() {
        joining = false;
        joinQueue.clear();
        Notification::create("Joined the collab!", NotificationIcon::Success)->show();
        if (joinSong <= 0) { // a normal built-in track: the same on every server
            this->applyJoinSong(0);
        }
        else if (MusicDownloadManager::sharedState()->isSongDownloaded(joinSong)) {
            this->applyJoinSong(joinSong);
        }
        else {
            int sid = joinSong;
            askDownloadSong(
                sid, joinSongName.empty() ? "Unknown title" : joinSongName, joinSongArtist,
                [this, sid]() { this->applyJoinSong(sid); } // only after a successful download
            );
        }
    }

    void processJoin() {
        if (!joining) return;
        auto editor = LevelEditorLayer::get();
        if (!editor || !joinGotFirst) return;
        if (!joinQueue.empty()) {
            auto m = joinQueue.front();
            joinQueue.pop_front();
            joinIdle = 0;
            auto type = m["type"].asString().unwrapOr("");
            if (type == "settings") {
                joinObjTotal = std::max(joinObjTotal, (int)m["objs"].asInt().unwrapOr(0));
                if (m.contains("song")) {
                    joinSong = (int)m["song"].asInt().unwrapOr(joinSong);
                    joinTrack = (int)m["track"].asInt().unwrapOr(0);
                    joinSongIDs = m["songs"].asString().unwrapOr("");
                    joinSfxIDs = m["sfx"].asString().unwrapOr("");
                }
                joinSongName = m["sname"].asString().unwrapOr(joinSongName);
                joinSongArtist = m["sartist"].asString().unwrapOr(joinSongArtist);
                auto lname = m["lname"].asString().unwrapOr("");
                if (!lname.empty() && editor->m_level) editor->m_level->m_levelName = lname;
                joinSettingsDone = true;
            }
            else if (type == "add") {
                auto data = m["data"].asString().unwrapOr("");
                joinObjDone += (int)std::count(data.begin(), data.end(), ';');
            }
            historyMode = true; // these are the old messages of the room
            this->onMessage(m);
            historyMode = false;
            return;
        }
        if (++joinIdle > 30) this->finishJoin(); // nothing new for about half a second: done
    }

    void onMessage(matjson::Value const& msg) {
        auto type = msg["type"].asString().unwrapOr("");
        auto editor = LevelEditorLayer::get();

        if (type == "chat") {
            ChatMsg m;
            m.name = msg["name"].asString().unwrapOr("Friend");
            m.text = msg["text"].asString().unwrapOr("");
            if (m.text.size() > 400) m.text.resize(400);
            auto audio = msg["audio"].asString().unwrapOr("");
            if (!audio.empty()) {
                auto dec = geode::utils::base64::decode(audio, geode::utils::base64::Base64Variant::Normal);
                if (dec.isOk()) m.pcm = dec.unwrap();
                if (m.pcm.size() > (size_t)16000 * 2 * 16 || m.pcm.size() % 2) m.pcm.clear();
                m.dur = m.pcm.size() / 32000.f;
            }
            if (m.text.empty() && m.pcm.empty()) return;
            m.cid = msg["cid"].asString().unwrapOr("");
            m.n = (int)msg["n"].asInt().unwrapOr(0);
            m.ts = (int64_t)msg["ts"].asDouble().unwrapOr(0.0);
            if (m.ts <= 0) m.ts = epochMs();
            m.replyName = msg["rname"].asString().unwrapOr("");
            m.replyText = msg["rtext"].asString().unwrapOr("");
            if (m.replyText.size() > 200) m.replyText.resize(200);
            m.icon = (int)msg["icon"].asInt().unwrapOr(1);
            m.c1 = ccColor3B{
                (GLubyte)msg["r1"].asInt().unwrapOr(255), (GLubyte)msg["g1"].asInt().unwrapOr(255),
                (GLubyte)msg["b1"].asInt().unwrapOr(255)
            };
            m.c2 = ccColor3B{
                (GLubyte)msg["r2"].asInt().unwrapOr(255), (GLubyte)msg["g2"].asInt().unwrapOr(255),
                (GLubyte)msg["b2"].asInt().unwrapOr(255)
            };
            this->pushChat(std::move(m));
        }
        else if (type == "chatseen") {
            auto who = msg["name"].asString().unwrapOr("Friend");
            for (auto const& part : splitIds(msg["seen"].asString().unwrapOr(""))) {
                auto colon = part.find(':');
                if (colon == std::string::npos) continue;
                if (part.substr(0, colon) != clientId) continue; // about someone else's messages
                int n = std::atoi(part.c_str() + colon + 1);
                if (n > seenBy[who]) seenBy[who] = n;
            }
            this->onSeenChanged();
        }
        else if (type == "leave") {
            auto cid = msg["cid"].asString().unwrapOr("");
            auto name = msg["name"].asString().unwrapOr("Friend");
            bool host = msg["host"].asBool().unwrapOr(false);
            if (!cid.empty() && cid != clientId) peers.erase(cid); // their icon and screen disappear right away
            if (!historyMode && cid != clientId) {
                if (host && !isHost) this->hostLeft(name);
                else feedPush("", {255, 255, 255}, name + " left the editor", {255, 170, 80});
            }
        }
        else if (type == "ping") {
            auto text = msg["text"].asString().unwrapOr("hello");
            Notification::create("Friend: " + text, NotificationIcon::Info)->show();
        }
        else if (type == "settings" && editor) {
            if (settingsPopupOpen()) { // apply it right after the popup is closed
                pendingSettings = msg;
                hasPendingSettings = true;
            } else {
                this->applySettings(editor, msg);
            }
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
                moveTargets[ids[i]] = targets[i]; // updateMoves() glides the object there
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

// Watches my own fingers without taking the touches away from the editor.
class TouchTracker : public CCLayer {
public:
    static TouchTracker* create() {
        auto ret = new TouchTracker();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() {
        if (!CCLayer::init()) return false;
        this->setTouchMode(kCCTouchesOneByOne);
        this->setTouchEnabled(true);
        return true;
    }

    void registerWithTouchDispatcher() override {
        CCTouchDispatcher::get()->addTargetedDelegate(this, -550, false);
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
        auto& c = CollabClient::get();
        if (!c.active) return false;
        c.touchesDown[touch->getID()] = touch->getLocation();
        return true; // not swallowed: the editor still gets the touch
    }
    void ccTouchMoved(CCTouch* touch, CCEvent*) override {
        CollabClient::get().touchesDown[touch->getID()] = touch->getLocation();
    }
    void ccTouchEnded(CCTouch* touch, CCEvent*) override {
        CollabClient::get().touchesDown.erase(touch->getID());
    }
    void ccTouchCancelled(CCTouch* touch, CCEvent*) override {
        CollabClient::get().touchesDown.erase(touch->getID());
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
            ret->schedule(schedule_selector(CollabPoller::tick), 0.25f);
            ret->schedule(schedule_selector(CollabPoller::presTick), 0.15f);
            ret->schedule(schedule_selector(CollabPoller::editTick), 0.15f);
            ret->schedule(schedule_selector(CollabPoller::playTick), 0.1f);
            ret->scheduleUpdate();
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

    void presTick(float) {
        CollabClient::get().checkPresence();
    }

    void playTick(float) {
        CollabClient::get().pollPlay();
    }

    // every frame: send my playtest, show theirs
    void update(float dt) override {
        auto& c = CollabClient::get();
        c.samplePlayers();
        c.updateGhosts(dt);
        c.drawPeerViews(dt);
        c.updateHud();
        c.sampleTouches();
        c.updateTouches();
        c.updateMoves(dt);
        c.processJoin();
        c.updatePing();
    }

    // Going to a playtest only pauses this node, the session continues afterwards.
    // The session ends only when the editor scene is really gone.
    ~CollabPoller() override {
        auto& c = CollabClient::get();
        if (c.session == mySession) c.stop();
    }
};

// ---------------------------------------------------------------
// Twitch-style feed under the slider: new lines pop in at the bottom, older ones slide up,
// and every line fades away after a few seconds.
// ---------------------------------------------------------------
class ChatFeed : public CCNode {
    struct Line {
        Ref<CCNodeRGBA> node;
        float age = 0.f;
    };
    std::vector<Line> m_lines;
    float m_left = 0.f, m_bottom = 0.f, m_width = 0.f;
    static constexpr float kLineH = 11.5f;
    static constexpr size_t kMaxLines = 3;

public:
    inline static ChatFeed* s_current = nullptr;

    static ChatFeed* create() {
        auto ret = new ChatFeed();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() override {
        if (!CCNode::init()) return false;
        auto win = CCDirector::get()->getWinSize();
        m_left = win.width * 0.405f;   // the area under the slider
        m_width = win.width * 0.225f;
        m_bottom = win.height - 66.f;
        s_current = this;
        this->scheduleUpdate();
        return true;
    }

    ~ChatFeed() override {
        if (s_current == this) s_current = nullptr;
    }

    static void fadeAndRemove(CCNodeRGBA* node, float time) {
        if (!node) return;
        node->stopAllActions();
        node->runAction(CCSequence::create(CCFadeTo::create(time, 0), CCRemoveSelf::create(), nullptr));
    }

    void update(float dt) override {
        for (size_t i = 0; i < m_lines.size();) {
            m_lines[i].age += dt;
            if (m_lines[i].age > 8.f) {
                fadeAndRemove(m_lines[i].node, 0.4f);
                m_lines.erase(m_lines.begin() + i);
            }
            else ++i;
        }
    }

    void add(std::string const& name, ccColor3B nameColor, std::string const& text, ccColor3B textColor) {
        auto node = CCNodeRGBA::create();
        node->setCascadeOpacityEnabled(true);
        node->setOpacity(0);

        float x = 3.f;
        if (!name.empty()) {
            auto shown = name.size() > 12 ? name.substr(0, 11) + "." : name;
            auto nameLbl = CCLabelBMFont::create(shown.c_str(), "chatFont.fnt");
            nameLbl->setAnchorPoint({0.f, 0.5f});
            nameLbl->setScale(0.7f);
            nameLbl->setColor(nameColor);
            nameLbl->setPosition({x, 0.f});
            node->addChild(nameLbl, 2);
            x += nameLbl->getContentWidth() * 0.7f + 5.f;
        }
        auto t = text.size() > 60 ? text.substr(0, 57) + "..." : text;
        auto txt = CCLabelBMFont::create(t.c_str(), "chatFont.fnt");
        txt->setAnchorPoint({0.f, 0.5f});
        txt->setColor(textColor);
        txt->setScale(0.7f);
        float space = m_width - x - 3.f;
        if (txt->getContentWidth() * 0.7f > space && space > 20.f) txt->limitLabelWidth(space, 0.7f, 0.35f);
        txt->setPosition({x, 0.f});
        node->addChild(txt, 2);

        float w = x + txt->getContentWidth() * txt->getScale() + 4.f;
        auto bg = CCLayerColor::create(ccc4(0, 0, 0, 120), w, kLineH - 1.f);
        bg->setPosition({0.f, -(kLineH - 1.f) / 2.f});
        node->addChild(bg, 0);

        node->setPosition({m_left, m_bottom - 8.f});
        this->addChild(node);
        m_lines.push_back({node, 0.f});

        if (m_lines.size() > kMaxLines) { // too many: the oldest one leaves at the top
            fadeAndRemove(m_lines.front().node, 0.2f);
            m_lines.erase(m_lines.begin());
        }
        // everything slides up by one line, the new line fades in at the bottom
        for (size_t i = 0; i < m_lines.size(); i++) {
            size_t k = m_lines.size() - 1 - i;
            auto n = m_lines[i].node;
            n->stopActionByTag(77);
            auto mv = CCEaseOut::create(CCMoveTo::create(0.2f, ccp(m_left, m_bottom + k * kLineH)), 2.f);
            mv->setTag(77);
            n->runAction(mv);
        }
        node->runAction(CCFadeTo::create(0.2f, 255));
    }
};

bool feedPush(std::string const& name, ccColor3B nameColor, std::string const& text, ccColor3B textColor) {
    if (!ChatFeed::s_current) return false;
    ChatFeed::s_current->add(name, nameColor, text, textColor);
    return true;
}

void CollabClient::start(std::string const& code) {
    auto scene = CCDirector::get()->getRunningScene();
    if (!scene) return;
    if (auto old = scene->getChildByID("collab-poller"_spr)) {
        old->removeFromParent(); // calls stop()
    }

    ++session;
    firstPollDone = false;
    kickShown = false;
    historyMode = false;
    joining = false;
    joinQueue.clear();
    room = toUpper(code);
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
    this->resetChat();
    settingsTick = 0;
    lastSettings = settingsSnapshot(LevelEditorLayer::get());
    baseline.clear(); // what is already in the level now is only sent with "Send my level"
    if (auto ed = LevelEditorLayer::get(); ed && ed->m_objects) {
        for (auto obj : CCArrayExt<GameObject*>(ed->m_objects)) baseline.insert(obj);
    }
    scanTick = 0;
    active = true;

    std::random_device rd;
    clientId = fmt::format("{:08x}", rd());

    if (auto oldF = scene->getChildByID("collab-feed"_spr)) oldF->removeFromParent();
    if (auto feed = ChatFeed::create()) {
        feed->setID("collab-feed"_spr);
        scene->addChild(feed, 9600);
    }
    if (auto oldT = scene->getChildByID("collab-touch"_spr)) oldT->removeFromParent();
    if (auto tracker = TouchTracker::create()) {
        tracker->setID("collab-touch"_spr);
        scene->addChild(tracker, 99999);
    }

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
// Loading screen while joining a level with a code
// ---------------------------------------------------------------
class JoinLoader : public CCLayerColor {
    CCLabelBMFont* m_l1 = nullptr;
    CCLabelBMFont* m_l2 = nullptr;
    CCLabelBMFont* m_l3 = nullptr;

public:
    static JoinLoader* create() {
        auto ret = new JoinLoader();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() {
        if (!CCLayerColor::initWithColor(ccc4(0, 0, 0, 215))) return false;
        auto win = CCDirector::get()->getWinSize();
        auto title = CCLabelBMFont::create("Joining collab level...", "goldFont.fnt");
        title->setScale(0.9f);
        title->setPosition({win.width / 2, win.height / 2 + 70.f});
        this->addChild(title);
        auto mk = [&](float dy) {
            auto l = CCLabelBMFont::create("", "bigFont.fnt");
            l->setScale(0.5f);
            l->setPosition({win.width / 2, win.height / 2 + dy});
            this->addChild(l);
            return l;
        };
        m_l1 = mk(25.f);
        m_l2 = mk(-5.f);
        m_l3 = mk(-35.f);
        auto hint = CCLabelBMFont::create("Please wait (the server can take a minute to wake up)", "chatFont.fnt");
        hint->setScale(0.8f);
        hint->setPosition({win.width / 2, win.height / 2 - 75.f});
        this->addChild(hint);
        this->setTouchMode(kCCTouchesOneByOne);
        this->setTouchEnabled(true);
        this->schedule(schedule_selector(JoinLoader::tick), 0.1f);
        this->tick(0.f);
        return true;
    }

    void registerWithTouchDispatcher() override {
        CCTouchDispatcher::get()->addTargetedDelegate(this, -700, true); // blocks the editor while loading
    }
    bool ccTouchBegan(CCTouch*, CCEvent*) override { return true; }

    void tick(float) {
        auto& c = CollabClient::get();
        if (!c.joining) {
            this->removeFromParent();
            return;
        }
        m_l1->setString(c.joinConnected ? "Server: connected" : "Server: connecting...");
        m_l2->setString(c.joinSettingsDone ? "Level settings & colors: done" : "Level settings & colors: waiting...");
        m_l3->setString(
            (c.joinObjTotal > 0 ? fmt::format("Objects: {} / {}", c.joinObjDone, c.joinObjTotal)
                                : fmt::format("Objects: {}", c.joinObjDone)).c_str()
        );
    }
};

// ---------------------------------------------------------------
// Song download: wait screen -> "complete" + Continue, or "failed, retry?" No / Yes
// ---------------------------------------------------------------
class SongDownloadScreen : public CCLayerColor {
    int m_id = 0;
    std::string m_name;
    float m_elapsed = 0.f;
    CCLabelBMFont* m_status = nullptr;
    std::function<void()> m_onDone;

public:
    static void begin(int sid, std::string const& name, std::function<void()> onDone = nullptr) {
        auto scene = CCDirector::get()->getRunningScene();
        if (!scene) return;
        auto ret = new SongDownloadScreen();
        ret->m_onDone = onDone;
        if (ret->init(sid, name)) {
            ret->autorelease();
            scene->addChild(ret, 100001);
        }
        else delete ret;
    }

    bool init(int sid, std::string const& name) {
        if (!CCLayerColor::initWithColor(ccc4(0, 0, 0, 215))) return false;
        m_id = sid;
        m_name = name;
        auto win = CCDirector::get()->getWinSize();
        auto title = CCLabelBMFont::create("Downloading song...", "goldFont.fnt");
        title->setScale(0.9f);
        title->setPosition({win.width / 2, win.height / 2 + 60.f});
        this->addChild(title);
        auto nameLabel = CCLabelBMFont::create(name.c_str(), "bigFont.fnt");
        nameLabel->limitLabelWidth(win.width - 80.f, 0.55f, 0.2f);
        nameLabel->setPosition({win.width / 2, win.height / 2 + 20.f});
        this->addChild(nameLabel);
        auto idLabel = CCLabelBMFont::create(fmt::format("Song ID: {}", sid).c_str(), "chatFont.fnt");
        idLabel->setPosition({win.width / 2, win.height / 2 - 5.f});
        this->addChild(idLabel);
        m_status = CCLabelBMFont::create("Please wait", "bigFont.fnt");
        m_status->setScale(0.45f);
        m_status->setPosition({win.width / 2, win.height / 2 - 40.f});
        this->addChild(m_status);

        this->setTouchMode(kCCTouchesOneByOne);
        this->setTouchEnabled(true);
        MusicDownloadManager::sharedState()->downloadSong(sid);
        this->schedule(schedule_selector(SongDownloadScreen::tick), 0.25f);
        return true;
    }

    void registerWithTouchDispatcher() override {
        CCTouchDispatcher::get()->addTargetedDelegate(this, -710, true); // wait until it is finished
    }
    bool ccTouchBegan(CCTouch*, CCEvent*) override { return true; }

    void tick(float dt) {
        m_elapsed += dt;
        int id = m_id;
        std::string name = m_name;
        if (MusicDownloadManager::sharedState()->isSongDownloaded(id)) {
            FLAlertLayer::create(
                "Song downloaded", fmt::format("<cg>Song download complete!</c>\n{}", name), "Continue"
            )->show();
            if (m_onDone) m_onDone(); // the song exists now: use it
            this->removeFromParent(); // last: this node may be freed now
            return;
        }
        if (m_elapsed > 45.f) {
            auto done = m_onDone;
            createQuickPopup(
                "Download failed", "Song download failed.\nRetry?", "No", "Yes",
                [id, name, done](FLAlertLayer*, bool yes) {
                    if (yes) SongDownloadScreen::begin(id, name, done); // retry: back to the wait screen
                }
            );
            this->removeFromParent();
            return;
        }
        int dots = (int)(m_elapsed * 4.f) % 4;
        m_status->setString((std::string("Please wait") + std::string((size_t)dots, '.')).c_str());
    }
};

void askDownloadSong(int sid, std::string name, std::string artist, std::function<void()> onDone) {
    std::string by = artist.empty() ? "" : "\nby " + artist;
    createQuickPopup(
        "Download song?", fmt::format("<cy>{}</c>{}\nSong ID: <cg>{}</c>", name, by, sid), "No", "Yes",
        [sid, name, onDone](FLAlertLayer*, bool yes) {
            if (yes) SongDownloadScreen::begin(sid, name, onDone); // No: simply skip
        }
    );
}

void CollabClient::hostLeft(std::string const& name) {
    if (kickShown) return;
    kickShown = true;
    createQuickPopup(
        "Collab ended",
        fmt::format("<cy>{}</c> (the host) left the editor, so the collab was closed.\nYour copy of the level will be saved.", name),
        "OK", nullptr,
        [](FLAlertLayer*, bool) {
            auto editor = LevelEditorLayer::get();
            if (!editor) return;
            if (auto pause = EditorPauseLayer::create(editor)) pause->onSaveAndExit(nullptr); // save and leave
        }
    );
}

void CollabClient::startJoin(std::string const& code) {
    this->start(code);
    isHost = false;
    joining = true;
    joinGotFirst = false;
    joinConnected = false;
    joinSettingsDone = false;
    joinIdle = 0;
    joinObjTotal = 0;
    joinObjDone = 0;
    joinSong = 0;
    joinSongName.clear();
    joinSongArtist.clear();
    joinQueue.clear();
    autoSendLevel = false;
    if (auto scene = CCDirector::get()->getRunningScene()) {
        if (auto old = scene->getChildByID("collab-join-loader"_spr)) old->removeFromParent();
        if (auto loader = JoinLoader::create()) {
            loader->setID("collab-join-loader"_spr);
            scene->addChild(loader, 100000);
        }
    }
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
        if (obj) c.baseline.erase(obj);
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
        this->setTitle(CollabClient::get().active ? "Room: " + CollabClient::get().room : "Live Collab");

        m_input = TextInput::create(180.f, "Room code");
        m_input->setCommonFilter(CommonFilter::Alphanumeric);
        m_input->setMaxCharCount(12);
        if (!CollabClient::get().room.empty()) {
            m_input->setString(CollabClient::get().room);
        }
        m_mainLayer->addChildAtPosition(m_input, Anchor::Center, {0.f, 50.f});

        auto mk = [&](char const* text, SEL_MenuHandler cb, CCPoint pos) {
            auto spr = ButtonSprite::create(text);
            spr->setScale(0.7f);
            auto btn = CCMenuItemSpriteExtra::create(spr, this, cb);
            m_buttonMenu->addChildAtPosition(btn, Anchor::Center, pos);
        };
        mk("Connect", menu_selector(CollabPopup::onConnect), {-62.f, 5.f});
        mk("New room", menu_selector(CollabPopup::onNewRoom), {58.f, 5.f}); // one click: code + room + copy
        mk("Send my level", menu_selector(CollabPopup::onSendLevel), {-48.f, -45.f});
        mk("Copy", menu_selector(CollabPopup::onCopy), {80.f, -45.f});

        return true;
    }

    void onConnect(CCObject*) {
        auto code = m_input->getString();
        if (code.empty()) {
            FLAlertLayer::create("Oops", "Enter a room code first.", "OK")->show();
            return;
        }
        CollabClient::get().start(code);
        CollabClient::get().isHost = false;
        this->onClose(nullptr);
    }

    void onNewRoom(CCObject*) {
        auto code = makeRoomCode();
        auto& c = CollabClient::get();
        c.autoSendLevel = true; // the level goes into the room as soon as it is open
        c.start(code);
        c.isHost = true; // if I leave the editor, the others are told and the collab closes
        utils::clipboard::write(code);
        m_input->setString(code);
        this->setTitle("Room: " + code);
        Notification::create("Code " + code + " copied. Send it to your friend!", NotificationIcon::Success)->show();
    }

    void onCopy(CCObject*) {
        auto& c = CollabClient::get();
        auto code = c.active ? c.room : m_input->getString();
        if (code.empty()) {
            FLAlertLayer::create("Oops", "There is no code yet. Press New room.", "OK")->show();
            return;
        }
        utils::clipboard::write(code);
        Notification::create("Code " + code + " copied", NotificationIcon::Success)->show();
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
// "My Levels": join a friend's level with a code
// ---------------------------------------------------------------
class JoinPopup : public Popup {
protected:
    TextInput* m_input = nullptr;

    bool init() {
        if (!Popup::init(270.f, 150.f)) return false;
        this->setTitle("Join a level collab");

        m_input = TextInput::create(150.f, "Enter the code");
        m_input->setCommonFilter(CommonFilter::Alphanumeric);
        m_input->setMaxCharCount(12);
        m_mainLayer->addChildAtPosition(m_input, Anchor::Center, {-45.f, 20.f});

        auto pasteBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Paste"), this, menu_selector(JoinPopup::onPaste)
        );
        m_buttonMenu->addChildAtPosition(pasteBtn, Anchor::Center, {85.f, 20.f});

        auto joinBtn = CCMenuItemSpriteExtra::create(
            ButtonSprite::create("Join"), this, menu_selector(JoinPopup::onJoin)
        );
        m_buttonMenu->addChildAtPosition(joinBtn, Anchor::Center, {0.f, -35.f});
        return true;
    }

    void onPaste(CCObject*) {
        std::string clean;
        for (char c : utils::clipboard::read()) {
            if (std::isalnum((unsigned char)c)) clean += c;
        }
        m_input->setString(clean.substr(0, 12));
    }

    void onJoin(CCObject*) {
        auto code = toUpper(m_input->getString());
        if (code.empty()) {
            FLAlertLayer::create("Oops", "Enter the code first.", "OK")->show();
            return;
        }
        // a new local level, like the "+" button, then straight into the editor
        auto level = GJGameLevel::create();
        level->m_levelName = "Collab Level";
        level->m_levelType = GJLevelType::Editor;
        level->m_isEditable = true;
        if (auto mgr = LocalLevelManager::get()) {
            if (mgr->m_localLevels) mgr->m_localLevels->insertObject(level, 0);
        }
        g_pendingJoinCode = code;
        this->onClose(nullptr);
        CCDirector::get()->replaceScene(CCTransitionFade::create(0.5f, LevelEditorLayer::scene(level, false)));
    }

public:
    static JoinPopup* create() {
        auto ret = new JoinPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }
};

class $modify(CollabBrowser, LevelBrowserLayer) {
    bool init(GJSearchObject* search) {
        if (!LevelBrowserLayer::init(search)) return false;
        if (!search || search->m_searchType != SearchType::MyLevels) return true;

        auto win = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        CCNode* spr = makeJoinIcon();
        CCPoint at = {win.width * 0.862f, win.height * 0.083f}; // bottom right, left of the NEW button
        if (spr && spr->getContentWidth() > 1.f) {
            spr->setScale(38.f / spr->getContentWidth());
        }
        else { // the picture is missing: plain text button
            auto text = ButtonSprite::create("Join Collab");
            text->setScale(0.55f);
            spr = text;
            at = ccp(75.f, 28.f);
        }
        auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(CollabBrowser::onJoinCollab));
        btn->setPosition(at);
        btn->setID("join-collab-button"_spr);
        menu->addChild(btn);
        this->addChild(menu, 50);
        return true;
    }

    void onJoinCollab(CCObject*) {
        if (auto popup = JoinPopup::create()) popup->show();
    }
};

// ---------------------------------------------------------------
// Chat: a floating button in the editor and a pop-out chat window
// ---------------------------------------------------------------

// a rounded rectangle (bottom-left corner at 0,0) wrapped in a plain node
static CCNode* roundBox(float w, float h, float r, ccColor4F col) {
    auto holder = CCNode::create();
    holder->setContentSize({w, h});
    auto d = CCDrawNode::create();
    r = std::max(1.f, std::min(r, std::min(w, h) / 2.f - 0.5f));
    std::vector<CCPoint> pts;
    auto add = [&](CCPoint p) {
        // two points on top of each other would break the drawing
        if (!pts.empty() && std::fabs(pts.back().x - p.x) < 0.05f && std::fabs(pts.back().y - p.y) < 0.05f) return;
        pts.push_back(p);
    };
    auto arc = [&](float cx, float cy, float startDeg) {
        for (int i = 0; i <= 8; i++) {
            float a = (startDeg + 90.f * i / 8.f) * 3.14159265f / 180.f;
            add(CCPoint(cx + std::cos(a) * r, cy + std::sin(a) * r));
        }
    };
    arc(w - r, h - r, 0.f);
    arc(r, h - r, 90.f);
    arc(r, r, 180.f);
    arc(w - r, r, 270.f);
    if (pts.size() > 2 && std::fabs(pts.front().x - pts.back().x) < 0.05f &&
        std::fabs(pts.front().y - pts.back().y) < 0.05f) pts.pop_back();
    d->drawPolygon(pts.data(), (unsigned int)pts.size(), col, 0.f, ccc4f(0.f, 0.f, 0.f, 0.f));
    holder->addChild(d);
    return holder;
}

// a plain thin X
static void drawCross(CCDrawNode* d, CCPoint c, float size, float thick, ccColor4F col) {
    d->drawSegment(CCPoint(c.x - size, c.y - size), CCPoint(c.x + size, c.y + size), thick, col);
    d->drawSegment(CCPoint(c.x - size, c.y + size), CCPoint(c.x + size, c.y - size), thick, col);
}

// a small microphone
static void drawMic(CCDrawNode* d, CCPoint c, ccColor4F col) {
    d->drawSegment(CCPoint(c.x, c.y + 1.5f), CCPoint(c.x, c.y + 5.f), 2.6f, col);
    CCPoint prev;
    for (int i = 0; i <= 10; i++) {
        float a = (200.f + 140.f * i / 10.f) * 3.14159265f / 180.f;
        CCPoint p(c.x + std::cos(a) * 5.8f, c.y + 2.5f + std::sin(a) * 5.8f);
        if (i) d->drawSegment(prev, p, 0.8f, col);
        prev = p;
    }
    d->drawSegment(CCPoint(c.x, c.y - 3.3f), CCPoint(c.x, c.y - 6.f), 0.8f, col);
    d->drawSegment(CCPoint(c.x - 2.8f, c.y - 6.f), CCPoint(c.x + 2.8f, c.y - 6.f), 0.8f, col);
}

// a small "reply" arrow pointing left
static void drawReplyArrow(CCDrawNode* d, CCPoint c, ccColor4F col) {
    d->drawSegment(CCPoint(c.x - 6.f, c.y), CCPoint(c.x + 6.f, c.y), 1.2f, col);
    d->drawSegment(CCPoint(c.x - 6.f, c.y), CCPoint(c.x - 1.5f, c.y + 4.5f), 1.2f, col);
    d->drawSegment(CCPoint(c.x - 6.f, c.y), CCPoint(c.x - 1.5f, c.y - 4.5f), 1.2f, col);
}

// play triangle or pause bars
static void drawPlayGlyph(CCDrawNode* d, CCPoint c, bool playing, ccColor4F col) {
    d->clear();
    ccColor4F none = ccc4f(0.f, 0.f, 0.f, 0.f);
    if (!playing) {
        CCPoint tri[3] = {CCPoint(c.x - 3.f, c.y - 5.f), CCPoint(c.x + 5.f, c.y), CCPoint(c.x - 3.f, c.y + 5.f)};
        d->drawPolygon(tri, 3, col, 0.f, none);
    } else {
        CCPoint a[4] = {CCPoint(c.x - 4.f, c.y - 4.5f), CCPoint(c.x - 1.f, c.y - 4.5f),
                        CCPoint(c.x - 1.f, c.y + 4.5f), CCPoint(c.x - 4.f, c.y + 4.5f)};
        CCPoint b[4] = {CCPoint(c.x + 1.f, c.y - 4.5f), CCPoint(c.x + 4.f, c.y - 4.5f),
                        CCPoint(c.x + 4.f, c.y + 4.5f), CCPoint(c.x + 1.f, c.y + 4.5f)};
        d->drawPolygon(a, 4, col, 0.f, none);
        d->drawPolygon(b, 4, col, 0.f, none);
    }
}

// breaks a message into lines that fit maxW (in screen units at the given font scale)
static std::string wrapChat(std::string const& raw, float maxW, float scale) {
    auto measure = [&](std::string const& str) {
        auto l = CCLabelBMFont::create(str.c_str(), "chatFont.fnt");
        return l->getContentSize().width * scale;
    };
    std::string text = raw;
    for (auto& ch : text) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';

    std::string out, line;
    for (auto w : splitChar(text, ' ')) {
        if (w.empty()) continue;
        // a single word that is wider than the bubble gets cut up
        while (w.size() > 1 && measure(w) > maxW) {
            size_t n = w.size();
            while (n > 1 && measure(w.substr(0, n)) > maxW) n--;
            while (n > 1 && (static_cast<unsigned char>(w[n]) & 0xC0) == 0x80) n--; // keep UTF-8 whole
            if (!line.empty()) { out += line + "\n"; line.clear(); }
            out += w.substr(0, n) + "\n";
            w = w.substr(n);
        }
        auto cand = line.empty() ? w : line + " " + w;
        if (!line.empty() && measure(cand) > maxW) {
            out += line + "\n";
            line = w;
        } else {
            line = cand;
        }
    }
    out += line;
    return out;
}

static std::string clockText(float seconds) {
    int s = (int)std::round(seconds);
    return fmt::format("{}:{:02}", s / 60, s % 60);
}

// "2:14 PM", or "Dec 15, 2:14 PM" for another day (shown in your own time zone)
static std::string chatTime(int64_t tsMs) {
    std::time_t t = (std::time_t)(tsMs / 1000);
    std::time_t nowT = std::time(nullptr);
    std::tm tmv{}, nowTm{};
#ifdef GEODE_IS_WINDOWS
    localtime_s(&tmv, &t);
    localtime_s(&nowTm, &nowT);
#else
    localtime_r(&t, &tmv);
    localtime_r(&nowT, &nowTm);
#endif
    int h = tmv.tm_hour % 12;
    if (h == 0) h = 12;
    std::string out = fmt::format("{}:{:02} {}", h, tmv.tm_min, tmv.tm_hour >= 12 ? "PM" : "AM");
    if (tmv.tm_yday != nowTm.tm_yday || tmv.tm_year != nowTm.tm_year) {
        char buf[32];
        std::strftime(buf, sizeof(buf), "%b %d, ", &tmv);
        out = std::string(buf) + out;
    }
    return out;
}

// a short one-line version of a message, for the "replying to" quote
static std::string snippetOf(std::string s, size_t maxLen = 60) {
    for (auto& ch : s) if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
    if (s.size() <= maxLen) return s;
    size_t n = maxLen;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n) + "...";
}

// Watches touches on the message list without taking them away from the list,
// so a sideways swipe on a message can be noticed while up/down still scrolls.
class SwipeObserver : public CCLayer {
public:
    std::function<bool(CCPoint)> onBegan;
    std::function<void(CCPoint)> onMoved;
    std::function<void(bool)> onEnded; // true = cancelled

    static SwipeObserver* create() {
        auto ret = new SwipeObserver();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() {
        if (!CCLayer::init()) return false;
        this->setTouchMode(kCCTouchesOneByOne);
        this->setTouchEnabled(true);
        return true;
    }

    void registerWithTouchDispatcher() override {
        CCTouchDispatcher::get()->addTargetedDelegate(this, -540, false);
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
        return onBegan ? onBegan(touch->getLocation()) : false;
    }
    void ccTouchMoved(CCTouch* touch, CCEvent*) override {
        if (onMoved) onMoved(touch->getLocation());
    }
    void ccTouchEnded(CCTouch*, CCEvent*) override {
        if (onEnded) onEnded(false);
    }
    void ccTouchCancelled(CCTouch*, CCEvent*) override {
        if (onEnded) onEnded(true);
    }
};

class ChatPopup : public Popup {
protected:
    inline static ChatPopup* s_open = nullptr;

    static constexpr int REC_RATE = 16000;
    static constexpr int REC_MAX_SEC = 15;
    static constexpr float FOOTER_H = 11.f;

    TextInput* m_input = nullptr;
    ScrollLayer* m_scroll = nullptr;
    CCLabelBMFont* m_empty = nullptr;
    bool m_closing = false;
    float m_listW = 0.f, m_listH = 0.f;

    // keeping the window above the on-screen keyboard
    float m_baseY = 0.f;
    bool m_baseSet = false;

    // voice recording
    CCNode* m_micIdle = nullptr;
    CCNode* m_micRec = nullptr;
    CCNode* m_recBar = nullptr;
    CCLabelBMFont* m_recLabel = nullptr;
    FMOD::Sound* m_recSound = nullptr;
    bool m_recording = false;

    // voice playback
    FMOD::Sound* m_playSound = nullptr;
    FMOD::Channel* m_playChannel = nullptr;
    int m_playIdx = -1;
    struct Glyph { Ref<CCDrawNode> node; bool mine = false; };
    std::unordered_map<int, Glyph> m_glyphs;

    // rows (for swiping) and the time / seen labels under the bubbles
    struct RowRef {
        Ref<CCNode> row;
        Ref<CCNode> inner;
        Ref<CCDrawNode> arrow;
        float h = 0.f;
        int idx = 0;
    };
    std::vector<RowRef> m_rows;
    std::unordered_map<int, Ref<CCLabelBMFont>> m_footers;
    std::unordered_map<int, std::string> m_times;

    // swipe to reply
    int m_swRow = -1;
    CCPoint m_swStart;
    bool m_swEngaged = false;
    float m_swDx = 0.f;
    int m_replyIdx = -1;
    CCNode* m_replyBar = nullptr;
    CCMenuItemSpriteExtra* m_replyCancel = nullptr;
    CCLabelBMFont* m_replyTitle = nullptr;
    CCLabelBMFont* m_replyText = nullptr;
    Ref<CCNode> m_spacer; // keeps the last message above the reply bar

    bool init() {
        auto win = CCDirector::get()->getWinSize();
        float W = win.width - 96.f;
        float H = win.height - 24.f;
        if (!Popup::init(W, H)) return false;

        m_noElasticity = true; // we do our own pop animation
        if (m_bgSprite) m_bgSprite->setVisible(false);
        if (m_closeBtn) m_closeBtn->setVisible(false);

        // white panel
        auto panel = CCLayerColor::create(ccColor4B{255, 255, 255, 255}, W, H);
        m_mainLayer->addChild(panel, -10);

        // title: "<level name> Group Chat"
        std::string title = "Group Chat";
        if (auto ed = LevelEditorLayer::get()) {
            if (ed->m_level) {
                std::string n = std::string(ed->m_level->m_levelName);
                if (!n.empty()) title = n + " Group Chat";
            }
        }
        auto titleLbl = CCLabelBMFont::create(title.c_str(), "chatFont.fnt");
        titleLbl->setColor({0, 0, 0});
        titleLbl->setAnchorPoint({0.f, 0.5f});
        titleLbl->limitLabelWidth(W - 30.f, 0.9f, 0.3f);
        titleLbl->setPosition({14.f, H - 18.f});
        m_mainLayer->addChild(titleLbl);

        // thin line + soft shadow under the title bar
        auto line = CCLayerColor::create(ccColor4B{225, 225, 225, 255}, W, 1.f);
        line->setPosition({0.f, H - 36.f});
        m_mainLayer->addChild(line, 2);
        auto shadow = CCLayerGradient::create(ccColor4B{0, 0, 0, 45}, ccColor4B{0, 0, 0, 0});
        shadow->setContentSize({W, 7.f});
        shadow->setPosition({0.f, H - 36.f - 7.f});
        m_mainLayer->addChild(shadow, 2);

        // message list
        m_listW = W - 16.f;
        m_listH = H - 36.f - 60.f;
        m_scroll = ScrollLayer::create({m_listW, m_listH});
        m_scroll->setAnchorPoint({0.f, 0.f});
        m_scroll->setPosition({8.f, 60.f});
        m_scroll->m_contentLayer->setLayout(
            ColumnLayout::create()
                ->setAxisReverse(true)
                ->setAxisAlignment(AxisAlignment::End)
                ->setAutoGrowAxis(m_listH)
                ->setGap(3.f)
                ->setAutoScale(false)
        );
        m_mainLayer->addChild(m_scroll);

        m_empty = CCLabelBMFont::create("No messages yet. Say hi!", "chatFont.fnt");
        m_empty->setColor({160, 160, 160});
        m_empty->setScale(0.7f);
        m_empty->setPosition({W / 2.f, H / 2.f});
        m_mainLayer->addChild(m_empty);

        // "replying to ..." bar, sits right above the message box
        m_replyBar = CCNode::create();
        m_replyBar->setContentSize({m_listW, 26.f});
        m_replyBar->setPosition({8.f, 60.f});
        m_replyBar->addChild(CCLayerColor::create(ccColor4B{248, 248, 248, 255}, m_listW, 26.f), -1);
        m_replyBar->addChild(CCLayerColor::create(ccColor4B{225, 225, 225, 255}, m_listW, 1.f), 0);
        auto accent = roundBox(3.f, 18.f, 1.5f, ccc4f(0.12f, 0.55f, 1.f, 1.f));
        accent->setPosition({6.f, 4.f});
        m_replyBar->addChild(accent);
        m_replyTitle = CCLabelBMFont::create("Replying", "chatFont.fnt");
        m_replyTitle->setColor({30, 110, 200});
        m_replyTitle->setScale(0.45f);
        m_replyTitle->setAnchorPoint({0.f, 0.5f});
        m_replyTitle->setPosition({15.f, 18.f});
        m_replyBar->addChild(m_replyTitle);
        m_replyText = CCLabelBMFont::create("", "chatFont.fnt");
        m_replyText->setColor({110, 110, 110});
        m_replyText->setScale(0.45f);
        m_replyText->setAnchorPoint({0.f, 0.5f});
        m_replyText->setPosition({15.f, 7.f});
        m_replyBar->addChild(m_replyText);
        m_replyBar->setVisible(false);
        m_mainLayer->addChild(m_replyBar, 3);

        auto cancelLook = CCNode::create();
        cancelLook->setContentSize({22.f, 22.f});
        auto cancelX = CCDrawNode::create();
        drawCross(cancelX, {11.f, 11.f}, 4.5f, 1.1f, ccc4f(0.4f, 0.4f, 0.4f, 1.f));
        cancelLook->addChild(cancelX);
        m_replyCancel = CCMenuItemSpriteExtra::create(cancelLook, this, menu_selector(ChatPopup::onCancelReply));
        m_replyCancel->setVisible(false);
        m_buttonMenu->addChildAtPosition(m_replyCancel, Anchor::BottomLeft, {8.f + m_listW - 16.f, 60.f + 13.f});

        // bottom row: mic | message box | send
        float rowY = 30.f;
        float inputX = 8.f + 34.f + 6.f;
        float inputW = W - inputX - 8.f - 56.f - 6.f;
        float inputH = 40.f;

        // mic button (turns into a red cancel button while recording)
        auto micLook = CCNode::create();
        micLook->setContentSize({34.f, 34.f});
        m_micIdle = CCNode::create();
        m_micIdle->addChild(roundBox(34.f, 34.f, 17.f, ccc4f(0.12f, 0.55f, 1.f, 1.f)));
        auto micGlyph = CCDrawNode::create();
        drawMic(micGlyph, {17.f, 17.f}, ccc4f(1.f, 1.f, 1.f, 1.f));
        m_micIdle->addChild(micGlyph);
        m_micRec = CCNode::create();
        m_micRec->addChild(roundBox(34.f, 34.f, 17.f, ccc4f(0.9f, 0.2f, 0.2f, 1.f)));
        auto cancelGlyph = CCDrawNode::create();
        drawCross(cancelGlyph, {17.f, 17.f}, 6.f, 1.2f, ccc4f(1.f, 1.f, 1.f, 1.f));
        m_micRec->addChild(cancelGlyph);
        m_micRec->setVisible(false);
        micLook->addChild(m_micIdle);
        micLook->addChild(m_micRec);
        auto micBtn = CCMenuItemSpriteExtra::create(micLook, this, menu_selector(ChatPopup::onMic));
        m_buttonMenu->addChildAtPosition(micBtn, Anchor::BottomLeft, {8.f + 17.f, rowY});

        m_input = TextInput::create(CCSize{inputW, inputH}, "Message", "chatFont.fnt");
        m_input->setMaxCharCount(200);
        m_input->setFontScale(0.85f);
        m_input->setPlaceholderScale(0.8f);
        m_input->setTextColor(ccColor4B{0, 0, 0, 255});
        m_input->setPlaceholderColor(ccColor4B{90, 90, 90, 255});
        m_input->setEnterCallback([this](std::string const&) { this->onSend(nullptr); });
        // the on-screen keyboard would cover the box: lift the whole window above it
        m_input->setKeyboardOffsetCallback([this](float offset) { this->liftWindow(std::max(0.f, offset) + 6.f); });
        m_input->setKeyboardHideCallback([this]() { this->liftWindow(0.f); });
        m_mainLayer->addChildAtPosition(m_input, Anchor::BottomLeft, {inputX + inputW / 2.f, rowY});

        // shown instead of the message box while recording
        m_recBar = CCNode::create();
        m_recBar->setContentSize({inputW, inputH});
        m_recBar->addChild(roundBox(inputW, inputH, inputH / 2.f, ccc4f(1.f, 0.9f, 0.9f, 1.f)));
        auto dot = roundBox(10.f, 10.f, 5.f, ccc4f(0.9f, 0.15f, 0.15f, 1.f));
        dot->setPosition({16.f, inputH / 2.f - 5.f});
        m_recBar->addChild(dot);
        m_recLabel = CCLabelBMFont::create("Recording 0:00", "chatFont.fnt");
        m_recLabel->setColor({160, 30, 30});
        m_recLabel->setScale(0.75f);
        m_recLabel->setAnchorPoint({0.f, 0.5f});
        m_recLabel->setPosition({34.f, inputH / 2.f});
        m_recBar->addChild(m_recLabel);
        m_recBar->setPosition({inputX, rowY - inputH / 2.f});
        m_recBar->setVisible(false);
        m_mainLayer->addChild(m_recBar);

        auto sendSpr = ButtonSprite::create("Send", "goldFont.fnt", "GJ_button_02.png", 0.8f);
        sendSpr->setScale(0.8f);
        auto sendBtn = CCMenuItemSpriteExtra::create(sendSpr, this, menu_selector(ChatPopup::onSend));
        m_buttonMenu->addChildAtPosition(sendBtn, Anchor::BottomLeft, {W - 8.f - 28.f, rowY});

        // tall exit button on the right (a plain X)
        auto pill = roundBox(34.f, H, 17.f, ccc4f(1.f, 1.f, 1.f, 1.f));
        auto xd = CCDrawNode::create();
        drawCross(xd, {17.f, H / 2.f}, 7.f, 1.3f, ccc4f(0.f, 0.f, 0.f, 1.f));
        pill->addChild(xd);
        auto exitBtn = CCMenuItemSpriteExtra::create(pill, this, menu_selector(ChatPopup::onExit));
        m_buttonMenu->addChildAtPosition(exitBtn, Anchor::Right, {23.f, 0.f});

        // swipe-to-reply watcher on top of the list
        auto obs = SwipeObserver::create();
        obs->onBegan = [this](CCPoint p) { return this->swipeBegan(p); };
        obs->onMoved = [this](CCPoint p) { this->swipeMoved(p); };
        obs->onEnded = [this](bool cancelled) { this->swipeEnded(cancelled); };
        m_mainLayer->addChild(obs);

        // everything that was said before the window opened
        for (auto const& m : CollabClient::get().chatLog) this->addMessage(m);
        this->refreshSeen();

        this->schedule(schedule_selector(ChatPopup::tick), 0.1f);
        handleTouchPriority(this);
        s_open = this;

        // opening the window means you read what is there
        CollabClient::get().sendSeenIfNeeded();
        return true;
    }

    // ---------------- keyboard
    void liftWindow(float offset) {
        if (m_closing) return;
        if (!m_baseSet) {
            m_baseY = m_mainLayer->getPositionY();
            m_baseSet = true;
        }
        m_mainLayer->stopActionByTag(77);
        auto move = CCEaseOut::create(
            CCMoveTo::create(0.15f, CCPoint(m_mainLayer->getPositionX(), m_baseY + offset)), 2.f
        );
        move->setTag(77);
        m_mainLayer->runAction(move);
    }

    // ---------------- rows
    CCNode* makeRow(CollabClient::ChatMsg const& m) {
        return m.pcm.empty() ? this->makeTextRow(m) : this->makeVoiceRow(m);
    }

    // a row = the row node (placed by the list) + an inner node (slides when swiped)
    void registerRow(CollabClient::ChatMsg const& m, CCNode* row, CCNode* inner, float rowH) {
        auto arrow = CCDrawNode::create();
        drawReplyArrow(arrow, {16.f, rowH / 2.f}, ccc4f(0.45f, 0.45f, 0.45f, 1.f));
        arrow->setVisible(false);
        row->addChild(arrow, 0);
        RowRef r;
        r.row = Ref<CCNode>(row);
        r.inner = Ref<CCNode>(inner);
        r.arrow = Ref<CCDrawNode>(arrow);
        r.h = rowH;
        r.idx = m.idx;
        m_rows.push_back(std::move(r));
    }

    void addFooter(CCNode* inner, CollabClient::ChatMsg const& m, float bx, float bw) {
        auto timeStr = chatTime(m.ts);
        auto foot = CCLabelBMFont::create(timeStr.c_str(), "chatFont.fnt");
        foot->setScale(0.42f);
        foot->setColor({140, 140, 140});
        foot->setAnchorPoint({m.mine ? 1.f : 0.f, 0.5f});
        foot->setPosition({m.mine ? bx + bw - 3.f : bx + 3.f, FOOTER_H / 2.f + 1.f});
        inner->addChild(foot);
        m_footers[m.idx] = Ref<CCLabelBMFont>(foot);
        m_times[m.idx] = timeStr;
    }

    void addAvatarAndName(CCNode* inner, CollabClient::ChatMsg const& m, float bx, float bubbleTop, float rowH) {
        auto name = CCLabelBMFont::create(m.name.c_str(), "chatFont.fnt");
        name->setScale(0.5f);
        name->setColor({110, 110, 110});
        name->setAnchorPoint({0.f, 0.5f});
        name->setPosition({bx + 2.f, bubbleTop + 7.f});
        inner->addChild(name);

        auto sp = SimplePlayer::create(m.icon);
        sp->setColor(m.c1);
        sp->setSecondColor(m.c2);
        sp->setScale(0.62f);
        sp->setPosition({19.f, rowH - 17.f});
        inner->addChild(sp);
    }

    // the quoted message at the top of a bubble (22 units high)
    CCNode* makeQuote(CollabClient::ChatMsg const& m, float maxW, float& outW) {
        auto node = CCNode::create();
        auto nameLbl = CCLabelBMFont::create(m.replyName.c_str(), "chatFont.fnt");
        nameLbl->setScale(0.42f);
        nameLbl->setAnchorPoint({0.f, 0.5f});
        nameLbl->limitLabelWidth(maxW - 8.f, 0.42f, 0.2f);
        auto textLbl = CCLabelBMFont::create(m.replyText.c_str(), "chatFont.fnt");
        textLbl->setScale(0.45f);
        textLbl->setAnchorPoint({0.f, 0.5f});
        textLbl->limitLabelWidth(maxW - 8.f, 0.45f, 0.2f);
        if (m.mine) {
            nameLbl->setColor({255, 255, 255});
            textLbl->setColor({225, 238, 255});
        } else {
            nameLbl->setColor({30, 110, 200});
            textLbl->setColor({95, 95, 95});
        }
        float w = std::max(nameLbl->getScaledContentSize().width, textLbl->getScaledContentSize().width);
        auto bar = roundBox(2.5f, 22.f, 1.2f, m.mine ? ccc4f(1.f, 1.f, 1.f, 1.f) : ccc4f(0.12f, 0.55f, 1.f, 1.f));
        node->addChild(bar);
        nameLbl->setPosition({7.f, 15.f});
        textLbl->setPosition({7.f, 5.f});
        node->addChild(nameLbl);
        node->addChild(textLbl);
        outW = w + 7.f;
        node->setContentSize({outW, 22.f});
        return node;
    }

    CCNode* makeTextRow(CollabClient::ChatMsg const& m) {
        const float s = 0.58f, padX = 10.f, padY = 7.f;
        float maxTextW = m_listW * 0.55f;
        auto wrapped = wrapChat(m.text, maxTextW, s);
        auto lbl = CCLabelBMFont::create(wrapped.c_str(), "chatFont.fnt");
        lbl->setScale(s);
        lbl->setColor(m.mine ? ccColor3B{255, 255, 255} : ccColor3B{0, 0, 0});
        float tw = lbl->getContentSize().width * s;
        float th = lbl->getContentSize().height * s;

        bool hasQuote = !m.replyName.empty() || !m.replyText.empty();
        float qw = 0.f;
        CCNode* quote = hasQuote ? this->makeQuote(m, maxTextW, qw) : nullptr;

        float bw = std::max(tw, qw) + padX * 2.f;
        float bh = padY + th + padY + (hasQuote ? 26.f : 0.f);
        float nameH = m.mine ? 0.f : 12.f;
        float rowH = bh + nameH + FOOTER_H + 4.f;
        float y0 = FOOTER_H + 2.f; // bottom of the bubble

        auto row = CCNode::create();
        row->setContentSize({m_listW, rowH});
        auto inner = CCNode::create();
        inner->setContentSize({m_listW, rowH});
        row->addChild(inner, 1);

        float bx = m.mine ? m_listW - bw - 6.f : 38.f;
        auto bubble = roundBox(
            bw, bh, 12.f,
            m.mine ? ccc4f(0.12f, 0.55f, 1.f, 1.f) : ccc4f(0.93f, 0.93f, 0.93f, 1.f)
        );
        bubble->setPosition({bx, y0});
        inner->addChild(bubble);
        lbl->setPosition({bx + bw / 2.f, y0 + padY + th / 2.f});
        inner->addChild(lbl);
        if (quote) {
            quote->setPosition({bx + padX, y0 + padY + th + 4.f});
            inner->addChild(quote);
        }

        if (!m.mine) this->addAvatarAndName(inner, m, bx, y0 + bh, rowH);
        this->addFooter(inner, m, bx, bw);
        this->registerRow(m, row, inner, rowH);
        return row;
    }

    CCNode* makeVoiceRow(CollabClient::ChatMsg const& m) {
        bool hasQuote = !m.replyName.empty() || !m.replyText.empty();
        float qw = 0.f;
        CCNode* quote = hasQuote ? this->makeQuote(m, 150.f, qw) : nullptr;

        const float baseH = 34.f;
        float bw = std::max(160.f, qw + 20.f);
        float bh = baseH + (hasQuote ? 28.f : 0.f);
        float nameH = m.mine ? 0.f : 12.f;
        float rowH = bh + nameH + FOOTER_H + 4.f;
        float y0 = FOOTER_H + 2.f;
        float cy = y0 + baseH / 2.f; // middle of the play / waveform line

        auto row = CCNode::create();
        row->setContentSize({m_listW, rowH});
        auto inner = CCNode::create();
        inner->setContentSize({m_listW, rowH});
        row->addChild(inner, 1);

        float bx = m.mine ? m_listW - bw - 6.f : 38.f;
        auto fg = m.mine ? ccc4f(1.f, 1.f, 1.f, 1.f) : ccc4f(0.1f, 0.1f, 0.1f, 1.f);
        auto bubble = roundBox(
            bw, bh, 14.f,
            m.mine ? ccc4f(0.12f, 0.55f, 1.f, 1.f) : ccc4f(0.93f, 0.93f, 0.93f, 1.f)
        );
        bubble->setPosition({bx, y0});
        inner->addChild(bubble);
        if (quote) {
            quote->setPosition({bx + 10.f, y0 + baseH + 3.f});
            inner->addChild(quote);
        }

        // play button
        auto look = CCNode::create();
        look->setContentSize({26.f, 26.f});
        look->addChild(roundBox(
            26.f, 26.f, 13.f,
            m.mine ? ccc4f(1.f, 1.f, 1.f, 1.f) : ccc4f(0.1f, 0.1f, 0.1f, 1.f)
        ));
        auto glyph = CCDrawNode::create();
        drawPlayGlyph(
            glyph, {13.f, 13.f}, false,
            m.mine ? ccc4f(0.12f, 0.55f, 1.f, 1.f) : ccc4f(1.f, 1.f, 1.f, 1.f)
        );
        look->addChild(glyph);
        m_glyphs[m.idx] = Glyph{Ref<CCDrawNode>(glyph), m.mine};

        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        menu->setTouchPriority(-520); // above the scroll layer so the tap reaches the button
        auto btn = CCMenuItemSpriteExtra::create(look, this, menu_selector(ChatPopup::onPlay));
        btn->setTag(m.idx);
        btn->setPosition({bx + 8.f + 13.f, cy});
        menu->addChild(btn);
        inner->addChild(menu);

        // waveform
        auto wave = CCDrawNode::create();
        const int bars = 22;
        float wx = bx + 8.f + 26.f + 8.f;
        float ww = bw - (8.f + 26.f + 8.f) - 34.f;
        auto const* samples = reinterpret_cast<int16_t const*>(m.pcm.data());
        size_t n = m.pcm.size() / 2;
        for (int i = 0; i < bars; i++) {
            size_t a = n * i / bars, b = std::max(a + 1, n * (i + 1) / bars);
            int peak = 0;
            for (size_t k = a; k < b && k < n; k++) peak = std::max(peak, std::abs((int)samples[k]));
            float amp = std::min(1.f, peak / 12000.f);
            float h = 3.f + amp * 14.f;
            float x = wx + ww * i / (bars - 1);
            wave->drawSegment(CCPoint(x, cy - h / 2.f), CCPoint(x, cy + h / 2.f), 1.1f, fg);
        }
        inner->addChild(wave);

        auto dur = CCLabelBMFont::create(clockText(m.dur).c_str(), "chatFont.fnt");
        dur->setScale(0.55f);
        dur->setColor(m.mine ? ccColor3B{255, 255, 255} : ccColor3B{0, 0, 0});
        dur->setAnchorPoint({1.f, 0.5f});
        dur->setPosition({bx + bw - 10.f, cy});
        inner->addChild(dur);

        if (!m.mine) this->addAvatarAndName(inner, m, bx, y0 + bh, rowH);
        this->addFooter(inner, m, bx, bw);
        this->registerRow(m, row, inner, rowH);
        return row;
    }

    // ---------------- swipe to reply
    bool swipeBegan(CCPoint p) {
        if (m_closing) return false;
        auto lp = m_scroll->convertToNodeSpace(p);
        if (lp.x < 0.f || lp.y < 0.f || lp.x > m_listW || lp.y > m_listH) return false;
        for (size_t i = 0; i < m_rows.size(); i++) {
            auto& r = m_rows[i];
            auto rp = r.row->convertToNodeSpace(p);
            if (rp.x >= 0.f && rp.x <= m_listW && rp.y >= 0.f && rp.y <= r.h) {
                m_swRow = (int)i;
                m_swStart = p;
                m_swEngaged = false;
                m_swDx = 0.f;
                return true;
            }
        }
        return false;
    }

    void swipeMoved(CCPoint p) {
        if (m_swRow < 0 || m_swRow >= (int)m_rows.size()) return;
        float dx = p.x - m_swStart.x, dy = p.y - m_swStart.y;
        if (!m_swEngaged) {
            if (dx > 14.f && dx > std::fabs(dy) * 1.6f) m_swEngaged = true;
            else return;
        }
        m_swDx = dx;
        auto& r = m_rows[m_swRow];
        float off = std::max(0.f, std::min(dx, 56.f));
        r.inner->setPositionX(off);
        r.arrow->setVisible(off > 14.f);
    }

    void swipeEnded(bool cancelled) {
        if (m_swRow < 0 || m_swRow >= (int)m_rows.size()) { m_swRow = -1; return; }
        auto& r = m_rows[m_swRow];
        m_swRow = -1;
        bool trigger = m_swEngaged && !cancelled && m_swDx >= 40.f;
        m_swEngaged = false;
        r.inner->runAction(CCEaseOut::create(CCMoveTo::create(0.18f, CCPoint(0.f, 0.f)), 2.f));
        r.arrow->setVisible(false);
        if (trigger) this->setReply(r.idx);
    }

    void setReply(int idx) {
        auto& log = CollabClient::get().chatLog;
        if (idx < 0 || idx >= (int)log.size()) return;
        auto const& m = log[idx];
        m_replyIdx = idx;
        std::string who = m.mine ? "yourself" : m.name;
        m_replyTitle->setString(("Replying to " + who).c_str());
        auto snippet = m.pcm.empty() ? snippetOf(m.text, 70) : std::string("Voice message");
        m_replyText->setString(snippet.c_str());
        m_replyBar->setVisible(true);
        m_replyCancel->setVisible(true);
        this->showSpacer(true);
        if (m_input) m_input->focus();
    }

    void clearReply() {
        m_replyIdx = -1;
        m_replyBar->setVisible(false);
        m_replyCancel->setVisible(false);
        this->showSpacer(false);
    }

    void onCancelReply(CCObject*) {
        this->clearReply();
    }

    void replyFields(std::string& name, std::string& text) {
        auto& log = CollabClient::get().chatLog;
        if (m_replyIdx < 0 || m_replyIdx >= (int)log.size()) return;
        auto const& m = log[m_replyIdx];
        name = m.name;
        text = m.pcm.empty() ? snippetOf(m.text, 60) : std::string("Voice message");
    }

    void showSpacer(bool on) {
        auto cl = m_scroll->m_contentLayer;
        if (on && !m_spacer) {
            m_spacer = CCNode::create();
            m_spacer->setContentSize({m_listW, 28.f});
            cl->addChild(m_spacer);
            cl->updateLayout();
            cl->setPositionY(0.f);
        } else if (!on && m_spacer) {
            m_spacer->removeFromParent();
            m_spacer = nullptr;
            cl->updateLayout();
        }
    }

    // ---------------- sending
    void onSend(CCObject*) {
        auto& c = CollabClient::get();
        if (!c.active) {
            Notification::create("Not connected to a room", NotificationIcon::Error)->show();
            return;
        }
        std::string rn, rt;
        this->replyFields(rn, rt);

        if (m_recording) {
            auto pcm = this->stopRecorder();
            this->setRecordingUI(false);
            if (pcm.size() < (size_t)REC_RATE * 2 * 4 / 10) { // shorter than 0.4 s
                Notification::create("Voice message too short", NotificationIcon::Warning)->show();
                return;
            }
            c.sendVoice(pcm, rn, rt);
            if (!c.chatLog.empty()) this->addMessage(c.chatLog.back());
            this->clearReply();
            return;
        }

        auto text = m_input->getString();
        while (!text.empty() && text.back() == ' ') text.pop_back();
        size_t start = 0;
        while (start < text.size() && text[start] == ' ') start++;
        text = text.substr(start);
        if (text.empty()) return;

        c.sendChat(text, rn, rt);
        m_input->setString("");
        if (!c.chatLog.empty()) this->addMessage(c.chatLog.back());
        this->clearReply();
    }

    void onExit(CCObject*) {
        this->onClose(nullptr);
    }

    void finishClose() {
        Popup::onClose(nullptr);
    }

    // ---------------- recording
    void setRecordingUI(bool rec) {
        m_recording = rec;
        m_micIdle->setVisible(!rec);
        m_micRec->setVisible(rec);
        m_recBar->setVisible(rec);
        m_input->setVisible(!rec);
        m_input->setEnabled(!rec);
        if (rec) m_recLabel->setString("Recording 0:00");
    }

    void onMic(CCObject*) {
        if (m_recording) { // red button: throw the recording away
            this->stopRecorder();
            this->setRecordingUI(false);
            return;
        }
        this->stopPlayback();
        namespace perm = geode::utils::permission;
        if (perm::getPermissionStatus(perm::Permission::RecordAudio)) {
            this->startRecorder();
        } else {
            Ref<ChatPopup> self(this);
            perm::requestPermission(perm::Permission::RecordAudio, [self](bool granted) {
                if (granted) {
                    self->startRecorder();
                } else {
                    Notification::create(
                        "Microphone is off. Turn it on in the Geode launcher permissions.",
                        NotificationIcon::Error
                    )->show();
                }
            });
        }
    }

    void startRecorder() {
        if (m_recording || m_closing) return;
        auto engine = FMODAudioEngine::get();
        if (!engine || !engine->m_system) return;
        auto sys = engine->m_system;

        int drivers = 0, connected = 0;
        sys->getRecordNumDrivers(&drivers, &connected);
        if (drivers <= 0) {
            Notification::create("No microphone found", NotificationIcon::Error)->show();
            return;
        }

        FMOD_CREATESOUNDEXINFO ex;
        std::memset(&ex, 0, sizeof(ex));
        ex.cbsize = sizeof(ex);
        ex.numchannels = 1;
        ex.format = FMOD_SOUND_FORMAT_PCM16;
        ex.defaultfrequency = REC_RATE;
        ex.length = REC_RATE * 2 * REC_MAX_SEC;
        if (sys->createSound(nullptr, FMOD_OPENUSER | FMOD_LOOP_OFF | FMOD_CREATESAMPLE, &ex, &m_recSound) != FMOD_OK
            || !m_recSound) {
            m_recSound = nullptr;
            Notification::create("Could not start the microphone", NotificationIcon::Error)->show();
            return;
        }
        if (sys->recordStart(0, m_recSound, false) != FMOD_OK) {
            m_recSound->release();
            m_recSound = nullptr;
            Notification::create("Could not start recording", NotificationIcon::Error)->show();
            return;
        }
        this->setRecordingUI(true);
    }

    unsigned int recordPosition() {
        auto engine = FMODAudioEngine::get();
        unsigned int pos = 0;
        if (engine && engine->m_system) engine->m_system->getRecordPosition(0, &pos);
        return pos;
    }

    // stops the microphone and returns what was recorded (16 kHz mono 16-bit)
    std::vector<uint8_t> stopRecorder() {
        std::vector<uint8_t> out;
        if (!m_recSound) return out;
        auto engine = FMODAudioEngine::get();
        if (engine && engine->m_system) {
            auto sys = engine->m_system;
            unsigned int pos = 0;
            sys->getRecordPosition(0, &pos);
            bool stillRecording = false;
            sys->isRecording(0, &stillRecording);
            sys->recordStop(0);
            unsigned int maxPos = REC_RATE * REC_MAX_SEC;
            if (!stillRecording && pos == 0) pos = maxPos; // the buffer filled up
            pos = std::min(pos, maxPos);

            void* p1 = nullptr; void* p2 = nullptr;
            unsigned int l1 = 0, l2 = 0;
            if (pos > 0 && m_recSound->lock(0, pos * 2, &p1, &p2, &l1, &l2) == FMOD_OK) {
                if (p1 && l1) out.insert(out.end(), (uint8_t*)p1, (uint8_t*)p1 + l1);
                if (p2 && l2) out.insert(out.end(), (uint8_t*)p2, (uint8_t*)p2 + l2);
                m_recSound->unlock(p1, p2, l1, l2);
            }
        }
        m_recSound->release();
        m_recSound = nullptr;
        return out;
    }

    // ---------------- playback
    void onPlay(CCObject* sender) {
        int idx = static_cast<CCNode*>(sender)->getTag();
        bool wasThis = m_playIdx == idx;
        this->stopPlayback();
        if (wasThis) return; // second tap = stop
        auto& log = CollabClient::get().chatLog;
        if (idx < 0 || idx >= (int)log.size() || log[idx].pcm.empty()) return;
        auto& m = log[idx];

        auto engine = FMODAudioEngine::get();
        if (!engine || !engine->m_system) return;
        auto sys = engine->m_system;

        FMOD_CREATESOUNDEXINFO ex;
        std::memset(&ex, 0, sizeof(ex));
        ex.cbsize = sizeof(ex);
        ex.length = (unsigned int)m.pcm.size();
        ex.numchannels = 1;
        ex.defaultfrequency = REC_RATE;
        ex.format = FMOD_SOUND_FORMAT_PCM16;
        FMOD::Sound* snd = nullptr;
        if (sys->createSound(
                reinterpret_cast<char const*>(m.pcm.data()),
                FMOD_OPENMEMORY | FMOD_OPENRAW | FMOD_CREATESAMPLE | FMOD_2D | FMOD_LOOP_OFF, &ex, &snd
            ) != FMOD_OK || !snd) {
            Notification::create("Could not play this message", NotificationIcon::Error)->show();
            return;
        }
        FMOD::Channel* ch = nullptr;
        if (sys->playSound(snd, nullptr, false, &ch) != FMOD_OK || !ch) {
            snd->release();
            Notification::create("Could not play this message", NotificationIcon::Error)->show();
            return;
        }
        m_playSound = snd;
        m_playChannel = ch;
        m_playIdx = idx;
        this->drawGlyph(idx, true);
    }

    void drawGlyph(int idx, bool playing) {
        auto it = m_glyphs.find(idx);
        if (it == m_glyphs.end() || !it->second.node) return;
        drawPlayGlyph(
            it->second.node, {13.f, 13.f}, playing,
            it->second.mine ? ccc4f(0.12f, 0.55f, 1.f, 1.f) : ccc4f(1.f, 1.f, 1.f, 1.f)
        );
    }

    void releaseAudio() {
        if (m_playChannel) { m_playChannel->stop(); m_playChannel = nullptr; }
        if (m_playSound) { m_playSound->release(); m_playSound = nullptr; }
        if (m_recSound) {
            auto engine = FMODAudioEngine::get();
            if (engine && engine->m_system) engine->m_system->recordStop(0);
            m_recSound->release();
            m_recSound = nullptr;
        }
    }

    void stopPlayback() {
        if (m_playChannel) { m_playChannel->stop(); m_playChannel = nullptr; }
        if (m_playSound) { m_playSound->release(); m_playSound = nullptr; }
        if (m_playIdx >= 0) this->drawGlyph(m_playIdx, false);
        m_playIdx = -1;
    }

    void tick(float) {
        if (m_recording && m_recSound) {
            float sec = this->recordPosition() / (float)REC_RATE;
            bool full = sec >= REC_MAX_SEC - 0.2f;
            auto labelText = std::string(full ? "Max length " : "Recording ")
                + clockText(std::min(sec, (float)REC_MAX_SEC));
            m_recLabel->setString(labelText.c_str());
        }
        if (m_playChannel) {
            bool playing = false;
            if (m_playChannel->isPlaying(&playing) != FMOD_OK || !playing) this->stopPlayback();
        }
    }

public:
    static ChatPopup* current() { return s_open; }

    ~ChatPopup() {
        this->releaseAudio();
        if (s_open == this) s_open = nullptr;
    }

    static ChatPopup* create() {
        auto ret = new ChatPopup();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    void addMessage(CollabClient::ChatMsg const& m) {
        auto cl = m_scroll->m_contentLayer;
        bool atBottom = cl->getPositionY() > -30.f;
        if (m_spacer) m_spacer->removeFromParent();
        cl->addChild(this->makeRow(m));
        if (m_spacer) cl->addChild(m_spacer);
        cl->updateLayout();
        if (atBottom || m.mine) cl->setPositionY(0.f);
        if (m_empty) m_empty->setVisible(false);
        handleTouchPriority(this);
    }

    // "Seen" goes under the last of my messages that a friend has read
    void refreshSeen() {
        auto& c = CollabClient::get();
        int target = -1;
        for (auto const& m : c.chatLog) {
            if (m.mine && !c.readersOf(m.n).empty()) target = m.idx;
        }
        for (auto& [idx, lbl] : m_footers) {
            if (!lbl) continue;
            auto base = m_times.find(idx);
            if (base == m_times.end()) continue;
            std::string text = base->second;
            if (idx == target && idx < (int)c.chatLog.size()) {
                auto readers = c.readersOf(c.chatLog[idx].n);
                std::string who = "Seen";
                if (c.peers.size() > 1) {
                    who += " by ";
                    for (size_t i = 0; i < readers.size(); i++) {
                        if (i) who += ", ";
                        who += readers[i];
                    }
                }
                text += "  -  " + who;
            }
            lbl->setString(text.c_str());
        }
    }

    // opening: the window pops out
    void popOut() {
        m_mainLayer->setScale(0.3f);
        m_mainLayer->runAction(CCEaseBackOut::create(CCScaleTo::create(0.25f, 1.f)));
    }

    // closing: the window pops back in
    void onClose(CCObject*) {
        if (m_closing) return;
        m_closing = true;
        if (m_recording) { this->stopRecorder(); m_recording = false; }
        this->stopPlayback();
        this->runAction(CCFadeTo::create(0.2f, 0));
        m_mainLayer->runAction(CCSequence::create(
            CCEaseBackIn::create(CCScaleTo::create(0.2f, 0.01f)),
            CCCallFunc::create(this, callfunc_selector(ChatPopup::finishClose)),
            nullptr
        ));
    }
};

void CollabClient::pushChat(ChatMsg m) {
    m.idx = (int)chatLog.size();
    chatLog.push_back(m);
    if (m.mine) return;
    if (auto popup = ChatPopup::current()) {
        popup->addMessage(m);
        this->sendSeenIfNeeded(); // the window is open, so you are reading it
        return;
    }
    if (historyMode) return; // old messages from before I joined: no pop-up
    if (!m.pcm.empty()) {
        if (!feedPush(m.name, m.c1, "sent a voice message", {255, 170, 220})) {
            Notification::create(m.name + " sent a voice message", NotificationIcon::Info)->show();
        }
        return;
    }
    auto text = m.text;
    if (text.size() > 60) text = text.substr(0, 57) + "...";
    if (!feedPush(m.name, m.c1, text, {255, 255, 255})) {
        Notification::create(m.name + ": " + text, NotificationIcon::Info)->show();
    }
}

void CollabClient::onSeenChanged() {
    if (auto popup = ChatPopup::current()) popup->refreshSeen();
}

static void openChatWindow() {
    if (ChatPopup::current()) return;
    if (!CollabClient::get().active) {
        FLAlertLayer::create(
            "Chat", "Connect to a room first.\nOpen the pause menu and press <cy>Collab</c>.", "OK"
        )->show();
        return;
    }
    if (auto popup = ChatPopup::create()) {
        popup->show();
        popup->popOut();
    }
}

// The chat button: floats above the editor, tap to chat, hold and drag to move it anywhere.
class ChatFab : public CCLayer {
protected:
    CCNode* m_look = nullptr;
    bool m_down = false, m_moved = false;
    CCPoint m_grab, m_startPos;

    static bool overlayOpen() {
        if (ChatPopup::current()) return true;
        auto scene = CCDirector::get()->getRunningScene();
        if (!scene || !scene->getChildren()) return false;
        for (auto child : CCArrayExt<CCNode*>(scene->getChildren())) {
            if (!child) continue;
            if (typeinfo_cast<FLAlertLayer*>(child)) return true;
            if (typeinfo_cast<EditorPauseLayer*>(child)) return true;
        }
        return false;
    }

    bool init(CCPoint pos) {
        if (!CCLayer::init()) return false;
        CCNode* look = CCSprite::create("chat-icon.png"_spr);
        if (!look) {
            auto fallback = ButtonSprite::create("Chat");
            fallback->setScale(0.5f);
            look = fallback;
        }
        m_look = look;
        m_look->setPosition(pos);
        this->addChild(m_look);

        this->setTouchMode(kCCTouchesOneByOne);
        this->setTouchPriority(-300);
        this->setTouchEnabled(true);
        return true;
    }

public:
    static ChatFab* create(CCPoint pos) {
        auto ret = new ChatFab();
        if (ret->init(pos)) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool ccTouchBegan(CCTouch* touch, CCEvent*) override {
        for (CCNode* n = this; n; n = n->getParent()) {
            if (!n->isVisible()) return false;
        }
        if (overlayOpen()) return false;
        auto p = this->convertTouchToNodeSpace(touch);
        if (ccpDistance(p, m_look->getPosition()) > 22.f) return false;
        m_down = true;
        m_moved = false;
        m_grab = p;
        m_startPos = m_look->getPosition();
        m_look->stopAllActions();
        m_look->setScale(0.9f);
        return true;
    }

    void ccTouchMoved(CCTouch* touch, CCEvent*) override {
        if (!m_down) return;
        auto p = this->convertTouchToNodeSpace(touch);
        if (!m_moved && ccpDistance(p, m_grab) < 7.f) return;
        m_moved = true;
        m_look->setScale(1.1f);
        auto win = CCDirector::get()->getWinSize();
        auto np = m_startPos + (p - m_grab);
        np.x = std::max(18.f, std::min(win.width - 18.f, np.x));
        np.y = std::max(18.f, std::min(win.height - 18.f, np.y));
        m_look->setPosition(np);
    }

    void ccTouchEnded(CCTouch*, CCEvent*) override {
        if (!m_down) return;
        m_down = false;
        m_look->runAction(CCEaseBackOut::create(CCScaleTo::create(0.15f, 1.f)));
        if (m_moved) {
            auto win = CCDirector::get()->getWinSize();
            auto pos = m_look->getPosition();
            Mod::get()->setSavedValue<float>("chat-fab-x", pos.x / win.width);
            Mod::get()->setSavedValue<float>("chat-fab-y", pos.y / win.height);
        } else {
            openChatWindow();
        }
    }

    void ccTouchCancelled(CCTouch*, CCEvent*) override {
        if (!m_down) return;
        m_down = false;
        m_look->runAction(CCEaseBackOut::create(CCScaleTo::create(0.15f, 1.f)));
    }
};

class $modify(CollabEditorUI, EditorUI) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorUI::init(editor)) return false;

        // first time: left of the position slider at the top
        auto win = CCDirector::get()->getWinSize();
        CCPoint pos = {win.width / 2.f - 108.f, win.height - 24.f};
        if (auto slider = this->getChildByType<Slider>(0)) {
            pos = slider->getPosition() + CCPoint(-108.f, 0.f);
        }
        // after that: wherever it was dragged to
        auto mod = Mod::get();
        if (mod->hasSavedValue("chat-fab-x") && mod->hasSavedValue("chat-fab-y")) {
            pos = CCPoint(
                mod->getSavedValue<float>("chat-fab-x", 0.5f) * win.width,
                mod->getSavedValue<float>("chat-fab-y", 0.9f) * win.height
            );
        }
        if (auto fab = ChatFab::create(pos)) {
            fab->setID("chat-fab"_spr);
            this->addChild(fab, 100);
        }
        // opened from "Join Collab" in My Levels: connect once the scene is running
        if (!g_pendingJoinCode.empty()) {
            this->runAction(CCSequence::create(
                CCDelayTime::create(0.9f),
                CCCallFunc::create(this, callfunc_selector(CollabEditorUI::autoJoin)),
                nullptr
            ));
        }
        return true;
    }

    void autoJoin() {
        auto code = g_pendingJoinCode;
        g_pendingJoinCode.clear();
        if (!code.empty()) CollabClient::get().startJoin(code);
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
        menu->setPosition({60.f, winSize.height - 58.f}); // below the length label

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
