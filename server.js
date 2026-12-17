// Live Collab relay server (HTTP long polling, no dependencies)
const http = require("http");

const port = process.env.PORT || 8080;
const MAX_VOICE = 6;            // voice messages whose audio is kept per room
const MAX_LOG = 5000;            // messages kept per room
const ROOM_TTL = 2 * 60 * 60e3;  // delete rooms idle for 2 hours

const rooms = new Map(); // code -> { seq, log: [{seq, client, msg}], touched }

function getRoom(code) {
  let r = rooms.get(code);
  if (!r) {
    r = { seq: 0, log: [], touched: Date.now() };
    rooms.set(code, r);
  }
  r.touched = Date.now();
  return r;
}

function send(res, status, obj) {
  if (res.writableEnded || res.destroyed) return;
  res.writeHead(status, { "Content-Type": "application/json" });
  res.end(JSON.stringify(obj));
}

function pollPayload(room, client, since) {
  const msgs = room.log.filter((m) => m.seq > since && m.client !== client);
  // who else is here (cursor/selection), only if seen in the last 8 seconds
  const presence = [];
  if (room.presence) {
    const now = Date.now();
    for (const [c, p] of room.presence) {
      if (now - p.ts >= 8000) room.presence.delete(c);
      else if (c !== client) presence.push({ client: c, msg: p.msg });
    }
  }
  return { seq: room.seq, msgs, presence, pseq: room.pseq || 0 };
}

function playPayload(room, client, since) {
  const play = (room.play || []).filter((e) => e.seq > since && e.client !== client);
  return { seq: room.pseq || 0, play };
}

// Long polling: a request that has nothing new to say waits (up to a few seconds) and is
// answered the moment something happens, so updates arrive almost instantly.
const waiters = new Map(); // room code -> Set of waiting requests

function answer(w) {
  const room = getRoom(w.code);
  send(w.res, 200, w.kind === "poll" ? pollPayload(room, w.client, w.since) : playPayload(room, w.client, w.since));
}

function wake(code, kind, exceptClient) {
  const set = waiters.get(code);
  if (!set) return;
  for (const w of [...set]) {
    if (w.kind !== kind || w.client === exceptClient) continue;
    clearTimeout(w.timer);
    set.delete(w);
    answer(w);
  }
}

function park(code, kind, res, client, since, maxMs) {
  let set = waiters.get(code);
  if (!set) {
    set = new Set();
    waiters.set(code, set);
  }
  const w = { code, kind, res, client, since };
  w.timer = setTimeout(() => {
    set.delete(w);
    answer(w);
  }, maxMs);
  set.add(w);
  res.on("close", () => {
    clearTimeout(w.timer);
    set.delete(w);
  });
}

const server = http.createServer((req, res) => {
  const url = new URL(req.url, "http://localhost");

  // Health check
  if (req.method === "GET" && url.pathname === "/") {
    res.writeHead(200, { "Content-Type": "text/plain" });
    return res.end("live-collab server ok");
  }

  // GET /poll?room=ABC&client=ID&since=N[&wait=1]  -> messages and presence of the OTHERS
  if (req.method === "GET" && url.pathname === "/poll") {
    const code = url.searchParams.get("room");
    const client = url.searchParams.get("client");
    const since = parseInt(url.searchParams.get("since") || "0", 10) || 0;
    if (!code) return send(res, 400, { error: "no room" });
    const room = getRoom(code);
    const payload = pollPayload(room, client, since);
    if (url.searchParams.get("wait") !== "1" || payload.msgs.length > 0 || since === 0) {
      return send(res, 200, payload);
    }
    return park(code, "poll", res, client, since, 5000);
  }

  // GET /play?room=ABC&client=ID&since=N[&wait=1] -> live playtest and touch samples from the others
  if (req.method === "GET" && url.pathname === "/play") {
    const code = url.searchParams.get("room");
    const client = url.searchParams.get("client");
    const since = parseInt(url.searchParams.get("since") || "0", 10) || 0;
    if (!code) return send(res, 400, { error: "no room" });
    const room = getRoom(code);
    const payload = playPayload(room, client, since);
    if (url.searchParams.get("wait") !== "1" || payload.play.length > 0) {
      return send(res, 200, payload);
    }
    return park(code, "play", res, client, since, 5000);
  }

  // POST /send  body: { room, client, msg }
  if (req.method === "POST" && url.pathname === "/send") {
    let body = "";
    req.on("data", (chunk) => {
      body += chunk;
      if (body.length > 1e6) req.destroy();
    });
    req.on("end", () => {
      let data;
      try { data = JSON.parse(body); } catch { return send(res, 400, { error: "bad json" }); }
      if (!data.room || !data.client) return send(res, 400, { error: "missing fields" });
      const room = getRoom(data.room);
      // someone left the editor: forget their cursor/screen at once (the message itself stays in the log)
      if (data.msg && data.msg.type === "leave" && room.presence) room.presence.delete(data.client);
      // presence is not stored in the log, only the latest one per person
      if (data.msg && data.msg.type === "presence") {
        if (!room.presence) room.presence = new Map();
        room.presence.set(data.client, { msg: data.msg, ts: Date.now() });
        send(res, 200, { ok: true });
        return wake(data.room, "poll", data.client);
      }
      // live playtest samples: short-lived, not kept in the normal log
      if (data.msg && (data.msg.type === "play" || data.msg.type === "touch")) {
        room.pseq = (room.pseq || 0) + 1;
        if (!room.play) room.play = [];
        room.play.push({ seq: room.pseq, client: data.client, kind: data.msg.type, data: data.msg.data });
        if (room.play.length > 400) room.play.splice(0, room.play.length - 400);
        send(res, 200, { ok: true });
        return wake(data.room, "play", data.client);
      }
      room.seq += 1;
      const entry = { seq: room.seq, client: data.client, msg: data.msg };
      room.log.push(entry);
      // voice messages are big: only keep the audio of the latest few per room
      if (data.msg && data.msg.type === "chat" && data.msg.audio) {
        if (!room.voice) room.voice = [];
        room.voice.push(entry);
        while (room.voice.length > MAX_VOICE) {
          const old = room.voice.shift();
          if (old.msg) old.msg.audio = "";
        }
      }
      if (room.log.length > MAX_LOG) room.log.splice(0, room.log.length - MAX_LOG);
      send(res, 200, { ok: true, seq: room.seq });
      wake(data.room, "poll", data.client);
    });
    return;
  }

  send(res, 404, { error: "not found" });
});

setInterval(() => {
  const now = Date.now();
  for (const [code, r] of rooms) if (now - r.touched > ROOM_TTL) rooms.delete(code);
}, 10 * 60e3);

server.listen(port, () => console.log("Server running on port " + port));
