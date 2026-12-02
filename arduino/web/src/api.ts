// Talks to the firmware's HTTP routes in src/server.cpp, or to mock/server.mjs.

export interface Message {
  id: number;
  from: string;
  text: string;
  sentAt: number; // Date.now() time
  mine: boolean; // sent from this module
  sent: boolean; // transmitted over IR
  delivered: boolean; // acknowledged by the other module
  failed: boolean; // never acknowledged, gave up
}

export interface Link {
  connected: boolean; // the other module is heard over IR
  me: string; // this module's chat name, e.g. "Node01"
  peer: string; // the other module's name, "" until first heard
  baud: number; // current IR rate
  maxBaud: number;
  rxBad: number; // corrupted frames dropped since boot
}

export const MAX_MESSAGE_LENGTH = 120; // Messages::TEXT_MAX in the firmware

// The IR frames carry 7-bit ASCII only.
export const isSendable = (text: string) => /^[\x20-\x7e]*$/.test(text);

interface StatusJson {
  name: string;
  peer: string;
  link: boolean;
  baud: number;
  max_baud: number;
  rx_bad: number;
}

interface MessageJson {
  id: number;
  from: string;
  mine: boolean;
  state: "queued" | "sent" | "delivered" | "failed" | "received";
  age_ms: number;
  text: string;
}

// Dev only: which module this tab is when talking to the mock, which plays
// both. ?node=Node01 in the page URL, else NODE in vite.config.ts. The board
// ignores it, and production builds leave it out.
const NODE = import.meta.env.DEV ? (new URLSearchParams(location.search).get("node") ?? __NODE__) : "";

const api = (path: string) => (NODE ? `${path}?node=${encodeURIComponent(NODE)}` : path);

async function getJson<T>(path: string): Promise<T> {
  const response = await fetch(api(path), { cache: "no-store" });
  if (!response.ok) throw new Error(`${path}: ${response.status}`);
  return response.json();
}

const toLink = (status: StatusJson): Link => ({
  connected: status.link,
  me: status.name,
  peer: status.peer,
  baud: status.baud,
  maxBaud: status.max_baud,
  rxBad: status.rx_bad,
});

function toMessages(messages: MessageJson[]): Message[] {
  const now = Date.now();
  return messages.map((message) => ({
    id: message.id,
    from: message.from,
    text: message.text,
    sentAt: now - message.age_ms,
    mine: message.mine,
    sent: message.state === "sent" || message.state === "delivered",
    delivered: message.state === "delivered",
    failed: message.state === "failed",
  }));
}

export const getLink = async () => toLink(await getJson<StatusJson>("/status"));

export const getMessages = async () => toMessages(await getJson<MessageJson[]>("/messages"));

type Frame =
  | { type: "status"; status: StatusJson }
  | { type: "messages"; messages: MessageJson[] };

interface Listeners {
  onOpen: () => void;
  onLink: (link: Link) => void;
  onMessages: (messages: Message[]) => void;
  onClose: (opened: boolean) => void; // opened: false if it never connected
}

// Pushed updates from /ws. Only mock/server.mjs has it; the firmware does not.
export function subscribe({ onOpen, onLink, onMessages, onClose }: Listeners): () => void {
  const socket = new WebSocket(`${location.protocol === "https:" ? "wss" : "ws"}://${location.host}${api("/ws")}`);
  let opened = false;
  socket.onopen = () => {
    opened = true;
    onOpen();
  };
  socket.onmessage = (event) => {
    const frame: Frame = JSON.parse(event.data);
    if (frame.type === "status") onLink(toLink(frame.status));
    else if (frame.type === "messages") onMessages(toMessages(frame.messages));
  };
  socket.onclose = () => onClose(opened);
  return () => {
    socket.onclose = null;
    socket.close();
  };
}

export async function sendMessage(text: string): Promise<void> {
  const response = await fetch(api("/send"), {
    method: "POST",
    headers: { "Content-Type": "text/plain" },
    body: text,
  });
  if (!response.ok) {
    const reason = (await response.text()).trim();
    throw new Error(reason || `Send failed (${response.status})`);
  }
}
