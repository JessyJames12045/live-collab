const { WebSocketServer } = require("ws");

const port = process.env.PORT || 8080;
const wss = new WebSocketServer({ port });
const rooms = {}; // roomCode -> Set of sockets

wss.on("connection", (ws) => {
  ws.room = null;

  ws.on("message", (raw) => {
    let msg;
    try { msg = JSON.parse(raw); } catch { return; }

    // Join a room: { "type": "join", "room": "ABC123" }
    if (msg.type === "join") {
      ws.room = msg.room;
      if (!rooms[ws.room]) rooms[ws.room] = new Set();
      rooms[ws.room].add(ws);
      return;
    }

    // Forward everything else to the other people in the room
    if (ws.room && rooms[ws.room]) {
      for (const client of rooms[ws.room]) {
        if (client !== ws && client.readyState === 1) {
          client.send(JSON.stringify(msg));
        }
      }
    }
  });

  ws.on("close", () => {
    if (ws.room && rooms[ws.room]) {
      rooms[ws.room].delete(ws);
      if (rooms[ws.room].size === 0) delete rooms[ws.room];
    }
  });
});

console.log("Server running on port " + port);
