import type { ConnectResponse, ProcessInfo } from '../types';
import { BASE_URL, PROCESS_URL } from './urls';

// The list, process and tree pages are separate documents. What one leaves for
// another goes through sessionStorage: the session id grants access to the
// remote host, so it stays out of URLs (and the history) and out of storage
// that outlives the tab. Keyed by base URL, as builds may share an origin.
//
// A link opened in a new tab arrives there without this tab's sessionStorage.
// Its URL names the page it was on (?from=), which the new tab asks for the
// same data over a BroadcastChannel, reaching only pages of this origin.
const CONNECTION_KEY = `smapstrack.connection:${BASE_URL}`;
const PROCESSES_KEY = `smapstrack.processes:${BASE_URL}`;
const CHANNEL = `smapstrack.handoff:${BASE_URL}`;

/** How long a new tab waits for the page it was opened from. */
const ASK_TIMEOUT_MS = 3000;

export interface Handoff {
  connection: ConnectResponse;
  process: ProcessInfo;
}

type Message =
  | { type: 'ask'; from: string; pid: number; id: string }
  | { type: 'answer'; id: string; handoff: Handoff };

/** Not crypto.randomUUID, which plain http pages do not have. */
function randomId(): string {
  return Array.from(crypto.getRandomValues(new Uint32Array(2)), (n) => n.toString(36)).join('');
}

/** Names this page in the links on it. */
const PAGE_ID = randomId();

function save(key: string, value: unknown) {
  try {
    if (value === null) sessionStorage.removeItem(key);
    else sessionStorage.setItem(key, JSON.stringify(value));
  } catch {
    /* storage unavailable: the other page starts without it */
  }
}

function load<T>(key: string): T | null {
  try {
    return JSON.parse(sessionStorage.getItem(key) ?? 'null') as T | null;
  } catch {
    return null;
  }
}

/** Keeps this tab's connection across its pages and reloads; null forgets it, and the processes opened on it. */
export function saveConnection(connection: ConnectResponse | null) {
  save(CONNECTION_KEY, connection);
  if (connection === null) save(PROCESSES_KEY, null);
}

export function loadConnection(): ConnectResponse | null {
  return load<ConnectResponse>(CONNECTION_KEY);
}

/** Remembers a process opened in this tab; all of them, so the browser's Back finds the earlier ones. */
export function saveProcess(process: ProcessInfo) {
  save(PROCESSES_KEY, { ...load<Record<string, ProcessInfo>>(PROCESSES_KEY), [process.pid]: process });
}

/** Address of a process's page, for links on this page. */
export function processHref(pid: number): string {
  return `${PROCESS_URL}?pid=${pid}&from=${PAGE_ID}`;
}

/** What to track for the PID in this page's URL, as left by an earlier page in this tab. */
export function loadHandoff(): Handoff | null {
  const connection = loadConnection();
  const pid = new URLSearchParams(window.location.search).get('pid') ?? '';
  const process = load<Record<string, ProcessInfo>>(PROCESSES_KEY)?.[pid];
  return connection && process ? { connection, process } : null;
}

/** Asks the page this tab was opened from; null when it is gone, or there was none (a bookmark). */
export function requestHandoff(): Promise<Handoff | null> {
  const params = new URLSearchParams(window.location.search);
  const from = params.get('from');
  const pid = Number(params.get('pid'));
  if (!from || !pid) return Promise.resolve(null);

  return new Promise((resolve) => {
    const id = randomId();
    const channel = new BroadcastChannel(CHANNEL);
    const finish = (handoff: Handoff | null) => {
      window.clearTimeout(timer);
      channel.close();
      resolve(handoff);
    };
    const timer = window.setTimeout(() => finish(null), ASK_TIMEOUT_MS);
    channel.onmessage = (e: MessageEvent<Message>) => {
      if (e.data.type === 'answer' && e.data.id === id) finish(e.data.handoff);
    };
    channel.postMessage({ type: 'ask', from, pid, id } satisfies Message);
  });
}

/** Answers tabs opened from links on this page; `find` looks a listed process up. Returns the cleanup. */
export function serveHandoffs(find: (pid: number) => ProcessInfo | undefined): () => void {
  const channel = new BroadcastChannel(CHANNEL);
  channel.onmessage = (e: MessageEvent<Message>) => {
    if (e.data.type !== 'ask' || e.data.from !== PAGE_ID) return;
    const connection = loadConnection();
    const process = find(e.data.pid);
    if (connection && process) {
      channel.postMessage({ type: 'answer', id: e.data.id, handoff: { connection, process } } satisfies Message);
    }
  };
  return () => channel.close();
}

/** Drops ?from= once it has served its purpose. */
export function cleanUrl() {
  const params = new URLSearchParams(window.location.search);
  if (!params.has('from')) return;
  params.delete('from');
  window.history.replaceState(null, '', `${window.location.pathname}?${params}`);
}
