import { useEffect, useRef, useState } from "preact/hooks";
import { getLink, getMessages, sendMessage, subscribe, type Link, type Message } from "./api";
import { Sidebar } from "./components/Sidebar";
import { Messages } from "./pages/Messages";
import { Placeholder } from "./pages/Placeholder";

const POLL_MS = 1000;
const WS_RETRY_MS = 3000; // after a WebSocket that was open drops

const PLACEHOLDERS: Record<string, string> = {
  discover: "Discover",
  settings: "Settings",
  user: "User",
};

function currentPage() {
  const name = location.hash.slice(2);
  return Object.hasOwn(PLACEHOLDERS, name) ? name : "messages";
}

export function App() {
  const [page, setPage] = useState(currentPage);
  const [link, setLink] = useState<Link | null>(null);
  const [messages, setMessages] = useState<Message[]>([]);
  const latest = useRef(0);
  const live = useRef(false); // a WebSocket is open and pushing updates

  const refresh = async () => {
    const request = ++latest.current;
    let newLink: Link | null = null;
    let newMessages: Message[] | null = null;
    try {
      newLink = await getLink();
      newMessages = await getMessages();
    } catch {
      // The module is unreachable (WiFi dropped): "Connecting", last messages kept.
      newLink = null;
    }
    // Ignore a slow response that a newer request has overtaken.
    if (request !== latest.current) return;
    setLink(newLink);
    if (newMessages) setMessages(newMessages);
  };

  useEffect(() => {
    let timer: ReturnType<typeof setTimeout>;
    let retry: ReturnType<typeof setTimeout>;
    let stopped = false;
    let everLive = false;
    let unsubscribe = () => {};

    // Polls only while no WebSocket is pushing updates.
    const poll = async () => {
      if (!live.current) await refresh();
      if (!stopped) timer = setTimeout(poll, POLL_MS);
    };

    const connect = () => {
      unsubscribe = subscribe({
        onOpen: () => {
          live.current = everLive = true;
          latest.current++; // drop any poll still in flight
        },
        onLink: setLink,
        onMessages: setMessages,
        onClose: (opened) => {
          live.current = false;
          // No /ws at all (the board): polling only, no more attempts.
          if (!opened && !everLive) return;
          if (opened) setLink(null);
          if (!stopped) retry = setTimeout(connect, WS_RETRY_MS);
        },
      });
    };

    connect();
    poll();
    const onHashChange = () => setPage(currentPage());
    addEventListener("hashchange", onHashChange);
    return () => {
      stopped = true;
      live.current = false;
      clearTimeout(timer);
      clearTimeout(retry);
      unsubscribe();
      removeEventListener("hashchange", onHashChange);
    };
  }, []);

  const send = async (text: string) => {
    await sendMessage(text);
    if (!live.current) void refresh(); // the WebSocket pushes the change itself
  };

  return (
    <div class="h-dvh sm:p-2">
      <div class="flex h-full flex-col overflow-hidden sm:flex-row">
        <Sidebar link={link} page={page} />
        <main class="flex min-h-0 min-w-0 grow flex-col">
          {page === "messages" ? (
            <Messages messages={messages} connected={!!link?.connected} onSend={send} />
          ) : (
            <Placeholder title={PLACEHOLDERS[page]} />
          )}
        </main>
      </div>
    </div>
  );
}
