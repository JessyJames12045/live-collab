# Live Collab (Geode mod): chat feature handoff

Written for another Claude picking this project up. It covers what changed in the zip `live-collab-chat.zip` compared with the original `live-collab-main.zip`.

## Project basics
- Geode mod for Geometry Dash on **Android64**: id `tsundere.live-collab`, GD 2.2091, Geode 6.1.0.
- Purpose: two or more people edit one level together using a room code.
- Networking: HTTP polling against a small Node relay (`server.js`, hosted on Render). The client is `src/main.cpp` (one big file).
- Build: GitHub Actions (`.github/workflows/build.yml`, `geode-sdk/build-geode-mod@main`, `sdk: latest`). The user builds from their **phone**, so they can't run a compiler. They send screenshots of CI logs when it fails.
- Original `main.cpp` was about 1,680 lines. It is now about 3,080 lines.

## What the user asked for, in order
1. A chat button in the editor top bar (left of the position slider). It opens a pop-out window titled "<level name> Group Chat". Friends' texts appear, you can text and send voice, and a tall exit button on the right closes it. Pop-out animation on open, pop-in on close. The user supplied their own icon.
2. Fixes: broken bubbles on short messages, a taller message box, a plain "X" instead of the GD font, mic permission handling, and the chat button as a floating, draggable button.
3. Fix: the on-screen keyboard covered the message box, so the window should move up.
4. Swipe a message to reply to it, "Seen" receipts and sent-times, Messenger-style.

## Files changed
| File | Change |
|---|---|
| `src/main.cpp` | Nearly everything (see below) |
| `mod.json` | Version `v0.12.0`. Added `"resources": {"sprites": ["resources/chat-icon.png"]}`. (Two temporary "chat button X/Y" settings were added then removed.) |
| `resources/chat-icon.png` | New. User's icon, trimmed and resized to 128x128. Treated by Geode as a UHD source. Loaded with `"chat-icon.png"_spr` |
| `server.js` | Voice cap only (see Protocol) |
| `HANDOFF.md` | This file |

`CMakeLists.txt`, `package.json` and the workflow are unchanged.

## Message protocol (all go through the existing `/send` and `/poll`)
The server stores every message in the room log except `presence` and `play`. Others receive it via `/poll?since=`.

`type: "chat"`
- `name`, `text`
- `icon`, `r1 g1 b1`, `r2 g2 b2` (sender's icon and colors)
- `cid` (sender's client id), `n` (per-sender counter starting at 1)
- `ts` (ms since 1970, sender's clock, sent as a double)
- optional `rname`, `rtext` (quoted message for replies)
- optional voice: `audio` (base64 "Normal" variant of raw PCM16, 16 kHz, mono) and `dur` (seconds)

`type: "chatseen"`
- `name` (the reader)
- `seen`: `"cid:n,cid:n"`, the highest message number the reader has seen from each sender
- The sender finds the entry matching its own `clientId` and records `seenBy[readerName] = n`
- "Seen" uses per-sender counters, not timestamps, so clock differences between phones don't matter

Server voice cap in `server.js`: `MAX_VOICE = 6`. Only the latest 6 voice messages per room keep their audio. Older ones get `msg.audio = ""`, so the client treats them as empty and skips them (it needs text or pcm to show a message).

## Code map in `src/main.cpp`
**Top of file (helpers):** `epochMs()`. New includes: `ScrollLayer`, `permission`, `base64`, `fmod.hpp`, `<ctime> <functional> <map> <cstring>`.

**`CollabClient` additions:**
- `ChatMsg` struct: name, text, icon, colors, `mine`, `pcm`, `dur`, `idx`, `cid`, `n`, `ts`, `replyName`, `replyText`.
- State: `chatLog`, `chatCounter`, `seenBy` (reader name to number), `seenSent` (sender id to number).
- Methods: `resetChat()` (called from `start()` and `stop()`), `readersOf(n)`, `sendSeenIfNeeded()`, `makeMyChat(...)`, `chatJson(...)`, `sendChat(text, replyName, replyText)`, `sendVoice(pcm, replyName, replyText)`.
- Declared in the class, defined after `ChatPopup`: `pushChat(ChatMsg)`, `onSeenChanged()`.
- `onMessage` has new branches for `"chat"` and `"chatseen"`.

**Chat block (before the pause-menu section):**
- Drawing helpers: `roundBox` (rounded rect from a `CCDrawNode` polygon inside a plain `CCNode`), `drawCross`, `drawMic`, `drawReplyArrow`, `drawPlayGlyph`.
- Text helpers: `wrapChat`, `clockText`, `chatTime`, `snippetOf`.
- `SwipeObserver`: a `CCLayer` that watches touches without swallowing them. Registered at priority **-540**, non-swallowing.
- `ChatPopup : public Popup` (details below).
- `openChatWindow()`.
- `ChatFab : public CCLayer`: the floating button (details below).
- `$modify(CollabEditorUI, EditorUI)`: adds the `ChatFab` in `init`.

## `ChatPopup` behavior
- **Layout:** the window is almost full-screen and white (panel `W = winWidth - 96`, `H = winHeight - 24`). It has a title bar with a shadow, a `ScrollLayer` message list, a reply bar, a bottom row (mic, `TextInput`, Send) and a tall white pill with a drawn X on the right. The default Popup bg and close button are hidden. `m_noElasticity = true`. Own animations: `popOut()` scales with ease-back-out, and `onClose` scales down with ease-back-in and then calls `Popup::onClose`.
- **Rows:** each row is a row node (placed by the list's `ColumnLayout`) plus an `inner` node. Swiping moves `inner`, because the layout would overwrite the row's own position. Every row has a footer label showing the time. Text rows wrap with `wrapChat`. Voice rows show a play button, waveform and duration. Replies draw a quote block at the top of the bubble.
- **Keyboard:** `m_input->setKeyboardOffsetCallback` calls `liftWindow(offset + 6)`, which moves `m_mainLayer` up with an action tagged 77. `setKeyboardHideCallback` moves it back.
- **Swipe to reply:** `SwipeObserver` reports begin, move and end. A row is engaged when the finger moves right more than 14 units and more than 1.6 times the vertical movement. The row follows the finger, capped at 56 units. Releasing at 40 units or more calls `setReply(idx)`. The reply bar above the input shows the quoted message. A spacer node (28 units) keeps the last message above the bar. The reply attaches to the next message, text or voice.
- **Seen:** `sendSeenIfNeeded()` runs when the window opens and whenever a message arrives while it's open. `refreshSeen()` puts `"<time>  -  Seen"` (or `Seen by A, B` when more than one friend is present) under the **last of my messages** that anyone has read.
- **Voice recording:** mic button, then `geode::utils::permission` (`Permission::RecordAudio`, request if not granted), then FMOD: `System::createSound(OPENUSER)`, `recordStart(0, sound, false)`, 16 kHz mono PCM16, max 15 s. Press Send to finish and send; the red X on the mic cancels. Stopping reads the recorded samples from the sound's buffer and releases it. While recording, the text box is hidden and a red "Recording 0:05" bar replaces it.
- **Voice playback:** `createSound` from memory (`OPENMEMORY | OPENRAW`), `playSound`. A tick every 0.1 s detects the end. Tap again to stop.
- **Notifications:** if the window is closed and a message arrives, a Geode `Notification` shows. "Seen" is only sent when the window is actually open.

## `ChatFab` (floating button)
- A full-screen `CCLayer` that holds only the icon sprite. It uses touch mode one-by-one and priority **-300**, so it sits above the editor's own touches but below popups (the Geode/GD popups use about -500).
- `ccTouchBegan` ignores touches when any ancestor is hidden, when `FLAlertLayer` or `EditorPauseLayer` is in the scene, or when the chat is open.
- A touch within 22 units of the icon is claimed. A move of more than 7 units starts a drag, clamped to the screen. A release without a drag opens the chat.
- The position is saved as fractions of the window via `Mod::setSavedValue<float>("chat-fab-x"/"chat-fab-y")`.
- Default position: 108 units left of the position slider. It finds the slider with `getChildByType<Slider>(0)` and falls back to `(winW/2 - 108, winH - 24)`. This default is a guess from a screenshot, and the user can drag the button anyway.

## Compile errors already hit and fixed (from the user's CI logs)
1. `TextInput::defocus()` does not exist in Geode 6.1 (it has `focus()` / `unfocus()`). Call removed.
2. `CCLabelBMFont::setString` takes `const char*`, not `std::string`. Fixed with `.c_str()`.

## API facts verified against the Geode SDK (main branch = Geode 6.1.0)
These were checked by cloning `geode-sdk/geode` and `geode-sdk/bindings`.
- `geode::utils::permission::{getPermissionStatus, requestPermission}` with `Permission::RecordAudio`.
- `base64::encode/decode(…, Base64Variant::Normal)`.
- `TextInput`: `create(CCSize, placeholder, font)`, `setEnterCallback`, `setKeyboardOffsetCallback(Function<void(float)>)`, `setKeyboardHideCallback`, `setTextColor`, `setPlaceholderColor`, `setFontScale`, `setPlaceholderScale`, `setEnabled`, `focus`, `unfocus`. The default font scale is 0.6.
- `Popup::m_bgSprite` is a `NineSlice*` and `m_closeBtn` is a `Button*`. `Popup::onClose` is virtual. (I overrode it without `override`.)
- `ScrollLayer` is a `CCScrollLayerExt` with `m_contentLayer`. `handleTouchPriority(node)` is queued to the next frame and sets child priorities relative to the parent.
- `FMODAudioEngine::m_system` is `FMOD::System*`. The bundled `libfmod.so` exports `RecordStart`, `RecordStop`, `GetRecordPosition` and `PlaySound`. `CCDrawNode::drawSegment` / `drawPolygon` signatures confirmed.
- `Mod::hasSavedValue`, `getSavedValue<T>(key, default)` and `setSavedValue<T>` are available.

## Gotchas worth knowing
- `drawPolygon` produces artifacts if two consecutive points are identical. `roundBox` clamps the corner radius below half the shorter side and dedupes points. This was the cause of the "broken short bubbles" bug.
- Touch priorities in use: popup about -500, voice play-button menus -520 (above the scroll layer), swipe observer -540 non-swallowing, floating button -300.
- Wrapped rows live under a `ColumnLayout`, which resets child positions on `updateLayout()`. Anything that must move (swipe) goes in the row's `inner` node.
- The list is top-aligned with `AxisReverse`. "Scroll to bottom" means `m_contentLayer->setPositionY(0)`.
- `chatLog` and `seenBy` are cleared in `start()` and `stop()`. Late joiners replay old chat and `chatseen` messages from the server log, which restores history and "Seen".

## Test status (be honest about this)
- **Never compiled locally.** There is no NDK or bindings here. All verification was by reading SDK headers and the user's CI logs.
- Seen working on the user's phone (screenshots and a screen recording of earlier builds): chat window and animations, text bubbles, the plain X, the taller input, and voice recording and sending (a 0:02 voice bubble with waveform appeared). The keyboard-covering-the-box problem was seen in the recording.
- **Not yet built or tested:** the latest build with keyboard lift, swipe-to-reply, timestamps and Seen. Voice playback is unconfirmed. Two features are high-risk because they rely on touch ordering and a callback I couldn't run: the `SwipeObserver` swipe detection and `setKeyboardOffsetCallback`.

## Suggested next steps
1. Push the zip, run the Actions build, and fix any compile errors. Expect small ones; read the first error in the log.
2. On a phone, test: opening the chat, typing with the keyboard up, swiping a message right, the reply quote, times, and "Seen" appearing on the sender after the friend opens the chat.
3. If swiping never triggers, check touch priorities first. The `SwipeObserver` may be getting reset or shadowed, or the ScrollLayer may be stealing touches. Also check `Popup`'s own priority.
4. If the keyboard doesn't lift the window, check that the callback fires. It only fires when the keyboard rectangle overlaps the input.
5. Possible follow-ups: an unread badge on the floating button, typing indicator, send on Enter, deleting messages, and saving chat history between editor sessions.

---
# Addendum (v0.13.0): smooth movement, show touches, playtest display

Added by the Claude that built the sync/ghost features (not the chat).

- **Smooth view of other people:** `drawPeerViews(dt)` runs every frame from `CollabPoller::update`. It eases each peer's screen area, icon and name toward the latest presence (`views` map) instead of jumping. `redrawPeers()` now only draws selection outlines (about 3 times a second). `ensureOverlays()` owns the three `CCDrawNode` layers (selection, view, touch) and removes old icons/labels when the editor layer changes (this fixed duplicated icons).
- **Hidden while playtesting:** when a peer has `playing == true`, their screen outline, normal icon and name are hidden. Only the ghost player (`updateGhosts`) with its name is shown.
- **Smooth object drags:** the `"mv"` handler no longer calls `moveObject` directly. It stores `moveTargets[id]`; `updateMoves(dt)` glides the object there every frame.
- **Show touches:** `TouchTracker` (a non-swallowing targeted touch layer, priority -550) records my fingers in `touchesDown`. `sampleTouches()` sends `type:"touch"` batches (`t;id,x,y;...` joined by `|`) through the same `/send` and `/play` ring as playtest samples (server stores `kind`). `ingestTouch` and `updateTouches` draw colored dots (peer's icon color) with smoothing. Touches are not sent while playtesting or while a popup / pause menu is open.
- **Rates:** `/poll` every 0.25 s, presence every 0.15 s (own timer `presTick`), `/play` every 0.1 s (always on now, not only while someone plays).
- Server: `/send` accepts `type:"touch"` like `"play"`; `/play` entries now carry `kind`.

---
# Addendum (v0.14.0): create a room with one click, join from "My Levels"

- **Host:** pause menu > Collab > **New room** makes a 6-letter code (`makeRoomCode`), opens the room, copies the code to the clipboard, and sets `autoSendLevel` so the whole level is sent as soon as the first poll succeeds. **Copy** copies the current code again. (The old Test button was removed.)
- **Friend:** `CollabBrowser` (hook on `LevelBrowserLayer::init`, only for `SearchType::MyLevels`) adds a **Join Collab** button. `JoinPopup` takes the code (with a Paste button), creates a new local `GJGameLevel` ("Collab Level", editor type, inserted into `LocalLevelManager::m_localLevels`), stores `g_pendingJoinCode`, and opens `LevelEditorLayer::scene`.
- `CollabEditorUI::init` sees `g_pendingJoinCode` and, 0.9 s later, calls `CollabClient::startJoin(code)`. That starts the normal session and sets `joining = true`. While joining, `poll()` puts the host's messages into `joinQueue`; `processJoin()` (called from `CollabPoller::update`) applies one message per frame and tracks `joinSettingsDone`, `joinObjDone / joinObjTotal`. `JoinLoader` is the full-screen loading overlay that shows these. After half a second with an empty queue, `finishJoin()` runs: it shows "Download song?" (title, artist, ID, No / Yes) if the host's song is a custom song that is not downloaded (`MusicDownloadManager::isSongDownloaded`).
- The host's full `settings` message now also carries `lname` (level name), `objs` (object count), `sname` and `sartist` (song title and artist).
- Replays rely on the server log (`MAX_LOG`, 5000 messages), so a very long session can lose the oldest objects for a new joiner. If that happens, make the host press **Send my level** after the joiner connects, or raise `MAX_LOG`.

---
# Addendum (v0.15.0): join icon, popup layout, song download flow

- **Join Collab** is now a round icon (`resources/join-collab.png`) on the left side of My Levels (above the two round buttons). If the image is missing it falls back to the old text button.
- **Collab popup:** buttons are scaled to 0.7 and spaced so they no longer overlap. The pause-menu **Collab** button sits lower so the level length label stays visible.
- **Song flow** (`askDownloadSong` / `SongDownloadScreen`): "Download song?" (No = skip, Yes) -> blocking "Downloading song..." screen (polls `isSongDownloaded` every 0.25 s) -> "Song download complete!" + **Continue**; after 45 s without success -> "Song download failed. Retry?" (No = skip, Yes = wait screen again).

---
# Addendum (v0.15.2)
- `sendMsg` merges waiting `add` / `del` / `upd` messages of the same kind into one (up to 250 ids) while another message is in flight. Fast placing no longer builds a queue of one-block messages (the friend's phone was falling behind on a slow connection).
- The Join Collab icon is now at the bottom right of My Levels, left of the NEW button. The picture is embedded (`src/join_icon.hpp`).

---
# Addendum (v0.16.0): live feed, join/leave/playtest notices, host leaves

- **`ChatFeed`** (node in the editor scene, id `collab-feed`, created in `CollabClient::start`) is a Twitch-style feed under the slider: max 3 lines, new line fades in at the bottom, older ones slide up, each fades after 8 s. `feedPush(name, nameColor, text, textColor)` is the way to add a line (returns false if the feed is not on screen). `pushChat` uses it for text and voice messages (the window being open still wins; then no pop-up).
- **Notices** come from `poll()`: a peer appears in presence = "joined the editor", `playing` flips = "started / ended a playtest", a peer disappears = "left the editor". They are skipped for the first poll (`historyMode` / `firstPollDone`) and while `processJoin` replays old messages, so old events never pop up.
- **Leaving:** `stop()` posts `type:"leave"` (`cid`, `name`, `host`, `reason`). Receivers erase that peer from `peers` at once (icon and screen vanish) and show "left the editor". The server also deletes that client's presence, and the presence timeout is 8 s now (was 12 s).
- **Host leaves:** `isHost` is set by **New room** (cleared by Connect / Join). When a host's `leave` arrives at someone who is not the host, `hostLeft()` shows "Collab ended" and, on OK, runs `EditorPauseLayer::onSaveAndExit` (saves, then goes back to the menu).

---
# Addendum (v0.17.0): less delay, ship cube, spider legs, ghost particles

- **Long polling (server + client):** `/poll` and `/play` accept `wait=1`. If nothing is new the server parks the request (max 5 s) and answers it the moment something happens (`wake()` after `/send`). The client asks again right away from the callback (`poll()` / `pollPlay()` chain; `pollTight` / `playTight` stop the chain if answers come back suspiciously fast, e.g. with an old server). The old timers are still there as a fallback.
- Smaller buffers: ghost playback 160 ms behind (was 250), touches 100 ms, play/touch batches every 70 ms, edit check every 0.15 s.
- **Ship:** the ghost gets an inner cube (`Ghost::in1/in2`) drawn behind the ship sprite.
- **Spider/robot legs:** the animation name is worked out from the movement (ground / speed / going up or down) for the spider and as a fallback for the robot, and applied with `runAnimation` (spider) / `tweenToAnimation` (robot) once it has been stable for 3 frames.
- **Particles:** `updateGhostFx` draws a ship/swing flame, ufo sparks, a wave line trail, ground dust and a take-off puff with a `CCDrawNode` (premultiplied colors).

---
# Addendum (v0.18.0): ms display, safer songs, other mods' objects

- **Ping label:** `onRtt()` smooths the round-trip time of the presence POSTs; `updatePing()` shows "NN ms" (green < 80, yellow < 160, orange < 300, red) at the bottom right: above the Rotate button in the editor, in the corner while playtesting.
- **Songs:** a song id is only written into a level when `isSongDownloaded(id)` (or it is a built-in track). `applySettings` no longer overwrites the song for a joined friend; while joining, `finishJoin()` applies it after the download question succeeds (`askDownloadSong(..., onDone)`). Reason: other servers (GDPS) have different song databases and an unknown id could crash the song menu.
- **Other mods' objects (Allium etc.):** `scanObjects()` (every ~0.6 s from `checkEdits`) tracks and sends objects that appeared without going through `createObject` / `createObjectsFromString`; every ~2.4 s it also sends `del` for tracked objects that vanished. Objects that were in the level when the session started (`baseline`) are only sent by **Send my level**.
