// Talks to the firmware's HTTP routes in src/server.cpp.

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

async function getJson<T>(path: string): Promise<T> {
  const response = await fetch(path, { cache: "no-store" });
  if (!response.ok) throw new Error(`${path}: ${response.status}`);
  return response.json();
}

export async function getLink(): Promise<Link> {
  const status = await getJson<StatusJson>("/status");
  return {
    connected: status.link,
    me: status.name,
    peer: status.peer,
    baud: status.baud,
    maxBaud: status.max_baud,
    rxBad: status.rx_bad,
  };
}

export async function getMessages(): Promise<Message[]> {
  const now = Date.now();
  const messages = await getJson<MessageJson[]>("/messages");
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

export async function sendMessage(text: string): Promise<void> {
  const response = await fetch("/send", {
    method: "POST",
    headers: { "Content-Type": "text/plain" },
    body: text,
  });
  if (!response.ok) {
    const reason = (await response.text()).trim();
    throw new Error(reason || `Send failed (${response.status})`);
  }
}
