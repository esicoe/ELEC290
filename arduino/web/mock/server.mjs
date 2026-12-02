// Stand-in for the firmware's web server (src/server.cpp), so the UI can be
// developed without boards. It plays both modules of a link (Node01 and
// Node02), each with its own message store like a real board:
//   - same routes, JSON and error texts as the firmware
//   - a client picks its module with ?node=Node01 on every request
//     (the firmware ignores the query, so the UI can always send it)
//   - the link is up only once both modules have a client (polling or /ws)
//   - a message reaches the other module only once delivered; a failed one
//     stays on the sender
//   - a WebSocket at /ws?node=... pushes each module's changes to its own
//     clients (the firmware has none; the UI falls back to polling there)
//
//   npm run mock                      then "npm run dev" with API = "mock" in vite.config.ts
//   PORT=9000 FAIL_CHANCE=0.5 npm run mock
//
// Type in this terminal to send as a module; see HELP below.

import { createServer } from "node:http";
import { createInterface } from "node:readline";
import { WebSocketServer } from "ws";

const PORT = Number(process.env.PORT ?? 8080);
const NODES = (process.env.NODES ?? "Node01,Node02").split(",");
const DEFAULT_NODE = NODES.includes("Node02") ? "Node02" : NODES[0]; // NODE_ID in include/node_config.h
if (NODES.length !== 2) throw new Error("NODES must name exactly two modules, e.g. Node01,Node02");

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
const FAIL_CHANCE = Number(process.env.FAIL_CHANCE ?? 0.05);
const BAD_FRAME_CHANCE = 0.01; // per second
const STATUS_PUSH_MS = 1000;
const PING_MS = 15_000;
// A module counts as present while it has a WebSocket open or has polled this
// recently (the UI polls every second). Like LINK_TIMEOUT_MS in fso_link.cpp.
const PRESENCE_MS = 4000;

const random = ([min, max]) => min + Math.random() * (max - min);
const log = (...args) => console.log(new Date().toISOString().slice(11, 23), ...args);

// ---------------------------------------------------------------------------
// State: one IR link, and a message store per module

const bootAt = Date.now();
// enabled: the /link console toggle. The link is only up while it is enabled
// and both modules have a client, so neither shows "Connected" alone.
const link = { enabled: true, baud: 9600, maxBaud: 9600, rxBad: 0 };
const nodes = new Map(
  NODES.map((name) => [name, { name, messages: [], newestId: 0, lastPoll: 0, heard: false }]),
);
const peerOf = (node) => nodes.get(NODES.find((name) => name !== node.name));

const sockets = (node) => [...wss.clients].filter((c) => c.node === node.name);
const isPresent = (node) => sockets(node).length > 0 || Date.now() - node.lastPoll < PRESENCE_MS;
const isLinkUp = () => link.enabled && NODES.every((name) => isPresent(nodes.get(name)));

// Logs and pushes a change in the link, and remembers each module once heard.
let wasUp = false;
function checkLink() {
  const up = isLinkUp();
  if (up) for (const node of nodes.values()) node.heard = true;
  if (up === wasUp) return;
  wasUp = up;
  const missing = NODES.filter((name) => !isPresent(nodes.get(name)));
  log(up ? "link up" : `link down (${link.enabled ? `waiting for ${missing.join(", ")}` : "/link off"})`);
  pushStatus();
}

const find = (node, id) => node.messages.find((m) => m.id === id);

function addMessage(node, from, text, state) {
  const message = { id: ++node.newestId, from, text, state, stampMs: Date.now() };
  node.messages.push(message);
  if (node.messages.length > CAPACITY) node.messages.shift();
  return message;
}

const statusJson = (node) => ({
  name: node.name,
  peer: peerOf(node).heard ? peerOf(node).name : "", // "" until first heard, like Link::peerName()
  link: isLinkUp(),
  baud: link.baud,
  max_baud: link.maxBaud,
  rx_bad: link.rxBad,
  uptime_ms: Date.now() - bootAt,
});

const messagesJson = (node) => {
  const now = Date.now();
  return node.messages.map((m) => ({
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

function setState(node, message, state) {
  message.state = state;
  log(`${node.name} #${message.id} ${state}`);
  pushMessages(node);
}

// The other module stores the message once it has it.
function deliver(to, from, text) {
  const message = addMessage(to, from.name, text, "received");
  log(`${to.name} #${message.id} received from ${from.name}: ${text}`);
  pushMessages(to);
}

function transmit(node, message) {
  // On the wire: STX..ETX at 10 bits per character, then the module's jitter.
  const airMs = ((message.text.length + FRAME_OVERHEAD) * 10 * 1000) / link.baud;
  setTimeout(() => {
    if (!find(node, message.id)) return; // dropped from the store
    setState(node, message, "sent");

    const fails = Math.random() < FAIL_CHANCE;
    setTimeout(
      () => {
        if (!find(node, message.id) || message.state !== "sent") return;
        if (fails || !isLinkUp()) {
          setState(node, message, "failed"); // the sender's store only
          return;
        }
        deliver(peerOf(node), node, message.text);
        setState(node, message, "delivered");
      },
      fails ? random(FAIL_MS) : random(DELIVER_MS),
    );
  }, airMs + random([30, 150]));
}

setInterval(() => {
  checkLink(); // a poller that stopped drops the link here
  if (isLinkUp() && Math.random() < BAD_FRAME_CHANCE) {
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

// ?node=Node01 picks the module; none means DEFAULT_NODE. undefined if unknown.
const nodeOf = (url) => nodes.get(new URL(url, "http://mock").searchParams.get("node") ?? DEFAULT_NODE);

function handleSend(res, node, body) {
  if (!isValidText(body)) {
    return text(res, 400, "Messages must be 1-120 plain ASCII characters\n");
  }
  if (!isLinkUp()) return text(res, 503, "No IR link\n");
  const pending = node.messages.filter((m) => m.state === "queued" || m.state === "sent").length;
  if (pending >= QUEUE_SIZE) return text(res, 503, "Send queue full, try again\n");

  const message = addMessage(node, node.name, body.toString("latin1"), "queued");
  log(`${node.name} #${message.id} queued: ${message.text}`);
  pushMessages(node);
  transmit(node, message);
  json(res, 202, { id: message.id });
}

const ROUTES = {
  "/status": { method: "GET", handle: (res, node) => json(res, 200, statusJson(node)) },
  "/messages": { method: "GET", handle: (res, node) => json(res, 200, messagesJson(node)) },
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
    const node = nodeOf(req.url);
    if (!node) return text(res, 400, "Unknown node\n");
    node.lastPoll = Date.now();
    checkLink();
    route.handle(res, node, Buffer.concat(chunks));
  });
});

// ---------------------------------------------------------------------------
// WebSocket: each client gets its own module's snapshot, then that module's
// changes as they happen. Nothing from one module reaches the other's clients.
//   {"type":"status","status":{...same as GET /status}}
//   {"type":"messages","messages":[...same as GET /messages]}

const wss = new WebSocketServer({ server, path: "/ws" });

function sendTo(node, frame) {
  const data = JSON.stringify(frame);
  for (const client of wss.clients) {
    if (client.node === node.name && client.readyState === client.OPEN) client.send(data);
  }
}

function pushStatus() {
  for (const node of nodes.values()) sendTo(node, { type: "status", status: statusJson(node) });
}

function pushMessages(node) {
  sendTo(node, { type: "messages", messages: messagesJson(node) });
}

wss.on("connection", (socket, req) => {
  const node = nodeOf(req.url);
  if (!node) return socket.close(1008, "Unknown node");
  socket.node = node.name;
  socket.alive = true;
  socket.on("pong", () => (socket.alive = true));
  socket.on("close", () => {
    log(`${node.name} ws closed (${sockets(node).length} open)`);
    checkLink();
  });
  log(`${node.name} ws open from ${req.socket.remoteAddress} (${sockets(node).length} open)`);
  checkLink(); // pushes status to everyone if this completes the pair
  socket.send(JSON.stringify({ type: "status", status: statusJson(node) }));
  socket.send(JSON.stringify({ type: "messages", messages: messagesJson(node) }));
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
// Console

const defaultPeer = peerOf(nodes.get(DEFAULT_NODE));

const HELP = `Type a line to deliver it to ${DEFAULT_NODE} from ${defaultPeer.name}, or:
  /from <node> <text>  deliver text from that module to the other (${NODES.join(", ")})
  /link                enable/disable the IR link (also down until both modules have a client)
  /bad                 count a corrupted frame (UI shows "Poor")
  /baud <n>            set the rate (${RATES.join(", ")})
  /clear               empty both message stores
  /help                this text`;

const commands = {
  from(name, ...words) {
    const from = nodes.get(name);
    const message = words.join(" ");
    if (!from || !message) return log(`usage: /from <${NODES.join("|")}> <text>`);
    deliver(peerOf(from), from, message.slice(0, TEXT_MAX));
  },
  link() {
    link.enabled = !link.enabled;
    log(`link ${link.enabled ? "enabled" : "disabled"}`);
    checkLink();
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
    for (const node of nodes.values()) {
      node.messages = [];
      pushMessages(node);
    }
    log("stores cleared");
  },
  help() {
    console.log(HELP);
  },
};

createInterface({ input: process.stdin }).on("line", (line) => {
  const input = line.trim();
  if (!input) return;
  if (!input.startsWith("/")) {
    return deliver(nodes.get(DEFAULT_NODE), defaultPeer, input.slice(0, TEXT_MAX));
  }
  const [name, ...args] = input.slice(1).split(/\s+/);
  const command = commands[name];
  if (!command) return log(`unknown command /${name}, try /help`);
  command(...args);
  pushStatus();
});

server.listen(PORT, () => {
  console.log(`Mock ${NODES.join(" + ")} on http://localhost:${PORT} (WebSocket /ws)`);
  console.log(`Pick a module with ?node=<name>; without it you are ${DEFAULT_NODE}.`);
  console.log(HELP);
});
