// Stand-in for the firmware's web server (src/server.cpp), so the UI can be
// developed without a board. Same routes, JSON and error texts, plus:
//   - a simulated peer that acknowledges our messages after a random delay
//     (the "delivered" read receipt); it only sends what you type here
//   - a WebSocket at /ws that pushes every change to all connected clients
//     (the firmware has none; the UI falls back to polling there)
//
//   npm run mock                      then "npm run dev" with API = "mock" in vite.config.ts
//   PORT=9000 PEER_NAME=Node03 npm run mock
//
// Type in this terminal to act as the peer; see HELP below.

import { createServer } from "node:http";
import { createInterface } from "node:readline";
import { WebSocketServer } from "ws";

const PORT = Number(process.env.PORT ?? 8080);
const NODE_NAME = process.env.NODE_NAME ?? "Node02"; // NODE_NAME in include/node_config.h
const PEER_NAME = process.env.PEER_NAME ?? "Node01";

// Limits from the firmware
const CAPACITY = 8; // Messages::CAPACITY
const TEXT_MAX = 120; // Messages::TEXT_MAX
const QUEUE_SIZE = 4; // fso_link.cpp: messages awaiting an acknowledgement
const LINE_MAX = 95; // server.cpp LINE_SIZE - 1: longest request line
const MAX_REQUEST_BODY = 127; // server.cpp SCRATCH_SIZE - 1
const FRAME_OVERHEAD = 19; // fso_link.cpp: 11 + NAME_MAX
const RATES = [1200, 2400, 4800, 9600];

// Simulation timing, in ms
const DELIVER_MS = [400, 3000]; // sent -> delivered
const FAIL_MS = [2000, 4000]; // sent -> failed, after the retries run out
const FAIL_CHANCE = 0.05;
const BAD_FRAME_CHANCE = 0.01; // per second
const STATUS_PUSH_MS = 1000;
const PING_MS = 15_000;

const random = ([min, max]) => min + Math.random() * (max - min);
const log = (...args) => console.log(new Date().toISOString().slice(11, 23), ...args);

// ---------------------------------------------------------------------------
// State, shared by every client

const bootAt = Date.now();
const link = { up: true, baud: 9600, maxBaud: 9600, rxBad: 0 };
let messages = []; // oldest first, at most CAPACITY
let newestId = 0;

const find = (id) => messages.find((m) => m.id === id);

function addMessage(from, text, state) {
  const message = { id: ++newestId, from, text, state, stampMs: Date.now() };
  messages.push(message);
  if (messages.length > CAPACITY) messages.shift();
  return message;
}

const statusJson = () => ({
  name: NODE_NAME,
  peer: PEER_NAME,
  link: link.up,
  baud: link.baud,
  max_baud: link.maxBaud,
  rx_bad: link.rxBad,
  uptime_ms: Date.now() - bootAt,
});

const messagesJson = () => {
  const now = Date.now();
  return messages.map((m) => ({
    id: m.id,
    from: m.from,
    mine: m.state !== "received",
    state: m.state,
    age_ms: now - m.stampMs,
    text: m.text,
  }));
};

// Messages::isValidText: 1-120 bytes, each 0x20-0x7E
const isValidText = (bytes) =>
  bytes.length >= 1 && bytes.length <= TEXT_MAX && bytes.every((b) => b >= 0x20 && b <= 0x7e);

// ---------------------------------------------------------------------------
// Simulated IR link

function setState(message, state) {
  message.state = state;
  log(`#${message.id} ${state}`);
  pushMessages();
}

function transmit(message) {
  // On the wire: STX..ETX at 10 bits per character, then the module's jitter.
  const airMs = ((message.text.length + FRAME_OVERHEAD) * 10 * 1000) / link.baud;
  setTimeout(() => {
    if (!find(message.id)) return; // dropped from the store
    setState(message, "sent");

    const fails = Math.random() < FAIL_CHANCE;
    setTimeout(
      () => {
        if (!find(message.id) || message.state !== "sent") return;
        if (fails || !link.up) {
          setState(message, "failed");
          return;
        }
        setState(message, "delivered");
      },
      fails ? random(FAIL_MS) : random(DELIVER_MS),
    );
  }, airMs + random([30, 150]));
}

function receive(text) {
  const message = addMessage(PEER_NAME, text.slice(0, TEXT_MAX), "received");
  log(`#${message.id} received from ${PEER_NAME}: ${message.text}`);
  pushMessages();
}

setInterval(() => {
  if (link.up && Math.random() < BAD_FRAME_CHANCE) {
    link.rxBad++;
    log(`bad frame (rx_bad ${link.rxBad})`);
  }
  pushStatus(); // keeps uptime moving for WebSocket clients
}, STATUS_PUSH_MS);

// ---------------------------------------------------------------------------
// HTTP, mirroring route() in src/server.cpp

const JSON_TYPE = "application/json";
const TEXT_TYPE = "text/plain";

function reply(res, status, type, body, headers = {}) {
  res.writeHead(status, {
    "Content-Type": type,
    "Content-Length": Buffer.byteLength(body),
    "Cache-Control": "no-store",
    "Access-Control-Allow-Origin": "*", // not on the board; lets tools call the mock directly
    Connection: "close",
    ...headers,
  });
  res.end(body);
}

const json = (res, status, value) => reply(res, status, JSON_TYPE, JSON.stringify(value));
const text = (res, status, body, headers) => reply(res, status, TEXT_TYPE, body, headers);

function handleSend(res, body) {
  if (!isValidText(body)) {
    return text(res, 400, "Messages must be 1-120 plain ASCII characters\n");
  }
  if (!link.up) return text(res, 503, "No IR link\n");
  const pending = messages.filter((m) => m.state === "queued" || m.state === "sent").length;
  if (pending >= QUEUE_SIZE) return text(res, 503, "Send queue full, try again\n");

  const message = addMessage(NODE_NAME, body.toString("latin1"), "queued");
  log(`#${message.id} queued: ${message.text}`);
  pushMessages();
  transmit(message);
  json(res, 202, { id: message.id });
}

const ROUTES = {
  "/status": { method: "GET", handle: (res) => json(res, 200, statusJson()) },
  "/messages": { method: "GET", handle: (res) => json(res, 200, messagesJson()) },
  "/send": { method: "POST", handle: handleSend },
};

const server = createServer((req, res) => {
  if (`${req.method} ${req.url} HTTP/1.1`.length > LINE_MAX) {
    return text(res, 414, "URI too long\n");
  }
  if (Number(req.headers["content-length"] ?? 0) > MAX_REQUEST_BODY) {
    req.resume();
    return text(res, 413, "Body too large\n");
  }

  const chunks = [];
  let size = 0;
  req.on("data", (chunk) => {
    size += chunk.length;
    if (size <= MAX_REQUEST_BODY) chunks.push(chunk);
  });
  req.on("end", () => {
    if (size > MAX_REQUEST_BODY) return text(res, 413, "Body too large\n");
    const path = req.url.split("?")[0];
    const route = ROUTES[path];
    if (!route) return text(res, 404, "Not found\n");
    if (route.method !== req.method) {
      return text(res, 405, "Method not allowed\n", { Allow: route.method });
    }
    route.handle(res, Buffer.concat(chunks));
  });
});

// ---------------------------------------------------------------------------
// WebSocket: every client gets a snapshot, then each change as it happens.
//   {"type":"status","status":{...same as GET /status}}
//   {"type":"messages","messages":[...same as GET /messages]}

const wss = new WebSocketServer({ server, path: "/ws" });

function broadcast(frame) {
  if (wss.clients.size === 0) return;
  const data = JSON.stringify(frame);
  for (const client of wss.clients) {
    if (client.readyState === client.OPEN) client.send(data);
  }
}

function pushStatus() {
  broadcast({ type: "status", status: statusJson() });
}

function pushMessages() {
  broadcast({ type: "messages", messages: messagesJson() });
}

wss.on("connection", (socket, req) => {
  socket.alive = true;
  socket.on("pong", () => (socket.alive = true));
  socket.on("close", () => log(`ws closed (${wss.clients.size} open)`));
  log(`ws open from ${req.socket.remoteAddress} (${wss.clients.size} open)`);
  socket.send(JSON.stringify({ type: "status", status: statusJson() }));
  socket.send(JSON.stringify({ type: "messages", messages: messagesJson() }));
});

setInterval(() => {
  for (const socket of wss.clients) {
    if (!socket.alive) {
      socket.terminate();
      continue;
    }
    socket.alive = false;
    socket.ping();
  }
}, PING_MS);

// ---------------------------------------------------------------------------
// Console: act as the peer

const HELP = `Type a line to receive it from ${PEER_NAME}, or:
  /link        toggle the IR link up/down
  /bad         count a corrupted frame (UI shows "Poor")
  /baud <n>    set the rate (${RATES.join(", ")})
  /clear       empty the message store
  /help        this text`;

const commands = {
  link() {
    link.up = !link.up;
    log(`link ${link.up ? "up" : "down"}`);
  },
  bad() {
    link.rxBad++;
    log(`rx_bad ${link.rxBad}`);
  },
  baud(arg) {
    const rate = Number(arg);
    if (!RATES.includes(rate)) return log(`baud must be one of ${RATES.join(", ")}`);
    link.baud = rate;
    log(`baud ${rate}`);
  },
  clear() {
    messages = [];
    log("store cleared");
    pushMessages();
  },
  help() {
    console.log(HELP);
  },
};

createInterface({ input: process.stdin }).on("line", (line) => {
  const input = line.trim();
  if (!input) return;
  if (!input.startsWith("/")) return receive(input);
  const [name, arg] = input.slice(1).split(/\s+/);
  const command = commands[name];
  if (!command) return log(`unknown command /${name}, try /help`);
  command(arg);
  pushStatus();
});

server.listen(PORT, () => {
  console.log(`Mock ${NODE_NAME} on http://localhost:${PORT} (WebSocket /ws), peer ${PEER_NAME}`);
  console.log(HELP);
});
