import { useRef } from "preact/hooks";
import type { Link } from "../api";
import { GearIcon, MessageIcon, TelescopeIcon, UserIcon } from "../icons";

const ITEMS = [
  // { page: "discover", label: "Discover", Icon: TelescopeIcon },
  { page: "messages", label: "Messages", Icon: MessageIcon },
  { page: "settings", label: "Settings", Icon: GearIcon },
  { page: "user", label: "User", Icon: UserIcon },
];

interface Props {
  link: Link | null;
  page: string;
}

// The link counts as poor while corrupted frames keep arriving.
const POOR_FOR_MS = 10_000;

function useQuality(link: Link | null) {
  const lastBad = useRef<{ count: number; at: number } | null>(null);
  if (!link) return null;
  const now = Date.now();
  if (lastBad.current === null) {
    lastBad.current = { count: link.rxBad, at: 0 };
  } else if (link.rxBad !== lastBad.current.count) {
    lastBad.current = { count: link.rxBad, at: now };
  }
  return now - lastBad.current.at < POOR_FOR_MS ? "Poor" : "Good";
}

export function Sidebar({ link, page }: Props) {
  const title = !link ? "Connecting" : link.connected ? "Connected" : "Disconnected";
  const quality = useQuality(link);
  return (
    <aside class="contents sm:flex sm:w-56 sm:shrink-0 sm:flex-col sm:border-r sm:border-line">
      <header class="border-b border-line px-5 py-3 sm:border-0 sm:pt-6">
        <h1 class="text-2xl sm:text-3xl" aria-live="polite">{title}</h1>
        {link && (
          <p class="mt-1 text-xs text-muted">
            {link.connected ? `${link.me} linked to ${link.peer} via IR.` : `${link.me}: no IR link.`}
          </p>
        )}
        {link?.connected && (
          <div class="flex flex-row gap-x-1">
            <p class="mt-1 rounded-md border p-1 text-xs text-muted">{quality}</p>
            <p class="mt-1 rounded-md border p-1 text-xs text-muted">{link.baud} baud</p>
          </div>
        )}
      </header>
      <nav class="order-last flex justify-around border-t border-line p-2 sm:order-none sm:grow sm:flex-col sm:justify-start sm:gap-1 sm:border-0">
        {ITEMS.map(({ page: name, label, Icon }) => (
          <a
            key={name}
            href={`#/${name}`}
            aria-current={name === page ? "page" : undefined}
            class={`flex flex-col items-center gap-1 rounded-lg border px-2 py-1 text-xs hover:bg-white/5 sm:flex-row sm:gap-3 sm:py-2 sm:text-sm ${
              name === page ? "border-line text-white" : "border-transparent text-muted"
            } ${name === "settings" ? "sm:mt-auto" : ""}`}
          >
            <Icon />
            {/* The module's chat name once known, e.g. "Node01" */}
            {name === "user" && link ? link.me : label}
          </a>
        ))}
      </nav>
    </aside>
  );
}
