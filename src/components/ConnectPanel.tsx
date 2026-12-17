import { useRef, useState } from 'react';
import { connect, ApiError } from '../api';
import type { ConnectResponse } from '../types';

type AuthMode = 'password' | 'key';
/** How a target was last authenticated: 'none' means it asked for nothing. */
type UsedAuth = AuthMode | 'none';

/** An SSH target as typed in the address field: `user@host[:port]`. */
interface Target {
  user: string;
  host: string;
  port: number;
}

const DEFAULT_PORT = 22;

/** `user@host`, with `:port` only when it is not the default. */
function formatAddress(target: Target): string {
  return `${target.user}@${target.host}${target.port !== DEFAULT_PORT ? `:${target.port}` : ''}`;
}

/** Non-secret fields are remembered per browser; passwords and keys never are. */
const STORAGE_KEY = 'smapstrack.connect';

interface Remembered {
  address: string;
  auth: UsedAuth;
}

function loadRemembered(): Remembered {
  const fallback: Remembered = { address: '', auth: 'none' };
  try {
    const raw = localStorage.getItem(STORAGE_KEY);
    if (!raw) return fallback;
    const stored = JSON.parse(raw) as Partial<Remembered> & {
      host?: string;
      port?: string;
      user?: string;
    };
    if (typeof stored.address === 'string') return { ...fallback, ...stored };
    // Older builds kept host, port and user apart.
    if (stored.host && stored.user) {
      const port = Number(stored.port) || DEFAULT_PORT;
      return {
        address: formatAddress({ user: stored.user, host: stored.host, port }),
        auth: 'none',
      };
    }
    return fallback;
  } catch {
    return fallback;
  }
}

function saveRemembered(value: Remembered) {
  try {
    localStorage.setItem(STORAGE_KEY, JSON.stringify(value));
  } catch {
    /* storage unavailable — ignore */
  }
}

/** Successful connections, most recent first; same non-secret fields plus what the host reported. */
const HISTORY_KEY = 'smapstrack.history';
const HISTORY_LIMIT = 10;

interface HistoryEntry extends Target {
  auth: UsedAuth;
  lastUsed: number;
  fingerprint?: string;
  uname?: string;
}

function loadHistory(): HistoryEntry[] {
  try {
    const raw = localStorage.getItem(HISTORY_KEY);
    const parsed: unknown = raw ? JSON.parse(raw) : [];
    return Array.isArray(parsed)
      ? (parsed as HistoryEntry[]).filter((e) => e && typeof e.host === 'string')
      : [];
  } catch {
    return [];
  }
}

function saveHistory(entries: HistoryEntry[]) {
  try {
    localStorage.setItem(HISTORY_KEY, JSON.stringify(entries));
  } catch {
    /* storage unavailable — ignore */
  }
}

function formatAgo(ms: number): string {
  const s = Math.max(0, Math.round((Date.now() - ms) / 1000));
  if (s < 60) return 'just now';
  if (s < 3600) return `${Math.floor(s / 60)} min ago`;
  if (s < 86400) return `${Math.floor(s / 3600)} h ago`;
  const days = Math.floor(s / 86400);
  return days < 30 ? `${days} d ago` : new Date(ms).toLocaleDateString();
}

const IPV4 = /^(25[0-5]|2[0-4]\d|1?\d?\d)(\.(25[0-5]|2[0-4]\d|1?\d?\d)){3}$/;
/** RFC 1123 host name; the server resolves it to an IPv4 address. */
const HOSTNAME = /^(?=.{1,253}$)[a-z\d]([a-z\d-]{0,61}[a-z\d])?(\.[a-z\d]([a-z\d-]{0,61}[a-z\d])?)*$/i;

/** An IPv4 address, or a host name that does not merely look like a broken one. */
function isHost(value: string): boolean {
  return IPV4.test(value) || (HOSTNAME.test(value) && !/^[\d.]+$/.test(value));
}

/** Parses `user@host[:port]`; the port defaults to 22. Null when malformed. */
function parseAddress(value: string): Target | null {
  const match = /^([^@\s]+)@([^@:\s]+)(?::(\d{1,5}))?$/.exec(value.trim());
  if (!match || !isHost(match[2])) return null;
  const port = match[3] === undefined ? DEFAULT_PORT : Number(match[3]);
  if (port < 1 || port > 65535) return null;
  return { user: match[1], host: match[2], port };
}

interface ConnectPanelProps {
  onConnected: (connection: ConnectResponse) => void;
  /** Shown above the form, e.g. why the previous session ended. */
  notice?: string | null;
}

export function ConnectPanel({ onConnected, notice }: ConnectPanelProps) {
  const initial = loadRemembered();
  const [address, setAddress] = useState(initial.address);
  const [auth, setAuth] = useState<AuthMode>(initial.auth === 'key' ? 'key' : 'password');
  /**
   * The target (formatted address) that asked for credentials. The password or
   * key fields show only while the address still names it; any other target is
   * first tried without credentials.
   */
  const [authFor, setAuthFor] = useState<string | null>(initial.auth !== 'none' ? initial.address : null);
  const [password, setPassword] = useState('');
  const [privateKey, setPrivateKey] = useState('');
  const [passphrase, setPassphrase] = useState('');

  const [history, setHistory] = useState<HistoryEntry[]>(loadHistory);
  const secretRef = useRef<HTMLInputElement & HTMLTextAreaElement>(null);
  const submitRef = useRef<HTMLButtonElement>(null);

  const [pending, setPending] = useState(false);
  const [error, setError] = useState<string | null>(null);

  const target = parseAddress(address);
  const targetId = target ? formatAddress(target) : null;
  const needsAuth = targetId !== null && targetId === authFor;
  const canSubmit = target !== null && (!needsAuth || auth === 'password' || privateKey.trim() !== '');

  async function loadKeyFile(file: File | undefined) {
    if (!file) return;
    setPrivateKey(await file.text());
  }

  /** Focuses the secret field once it has rendered for the current auth mode. */
  function focusSecret() {
    window.requestAnimationFrame(() => secretRef.current?.focus());
  }

  function pickEntry(entry: HistoryEntry) {
    const id = formatAddress(entry);
    setAddress(id);
    setAuthFor(entry.auth !== 'none' ? id : null);
    if (entry.auth !== 'none') setAuth(entry.auth);
    setError(null);
    if (entry.auth !== 'none') focusSecret();
    else window.requestAnimationFrame(() => submitRef.current?.focus());
  }

  function updateHistory(next: HistoryEntry[]) {
    setHistory(next);
    saveHistory(next);
  }

  async function submit(event: React.FormEvent) {
    event.preventDefault();
    if (!target || !targetId) return;
    setPending(true);
    setError(null);
    try {
      const response = await connect({
        ...target,
        ...(!needsAuth
          ? {}
          : auth === 'password'
            ? { password }
            : {
                private_key: privateKey,
                ...(passphrase ? { passphrase } : {}),
              }),
      });
      setPassword('');
      setPassphrase('');
      const used: UsedAuth = needsAuth ? auth : 'none';
      saveRemembered({ address: targetId, auth: used });
      const entry: HistoryEntry = {
        host: response.host,
        port: response.port,
        user: response.user,
        auth: used,
        lastUsed: Date.now(),
        fingerprint: response.fingerprint,
        uname: response.uname,
      };
      const entryId = formatAddress(entry);
      saveHistory([entry, ...history.filter((e) => formatAddress(e) !== entryId)].slice(0, HISTORY_LIMIT));
      onConnected(response);
    } catch (err) {
      const message = err instanceof Error ? err.message : String(err);
      if (!needsAuth && err instanceof ApiError && err.status === 401) {
        // The target wants credentials: ask for them, a key when it takes no password.
        setAuthFor(targetId);
        if (/does not accept passwords/i.test(message)) setAuth('key');
        setError(`${targetId} requires authentication. ${message}.`);
        focusSecret();
      } else {
        setError(message);
      }
    } finally {
      setPending(false);
    }
  }

  return (
    <section className="tool tool--narrow">
      <div className="card">
        <h2 className="card__title">Connect over SSH</h2>
        <p className="card__lead">
          The server opens the SSH session and reads <code>/proc</code> on the target; nothing is installed
          there.
        </p>

        {notice && <p className="alert alert--info">{notice}</p>}

        <form onSubmit={submit} className="form-grid">
          <label className="field field--full">
            <span className="field__label">Address</span>
            <input
              type="text"
              value={address}
              onChange={(e) => setAddress(e.target.value)}
              placeholder="user@192.168.1.1:2232"
              autoComplete="off"
              spellCheck={false}
              aria-invalid={address.trim() !== '' && target === null}
              aria-describedby="connect-address-hint"
              required
            />
            <span id="connect-address-hint" className="muted small">
              <code>user@host:port</code>; port 22 when omitted. A password or key is asked for only if the
              host needs one.
            </span>
          </label>

          {needsAuth && (
            <>
              <div className="segmented field--full" role="radiogroup" aria-label="Authentication">
                <button
                  type="button"
                  role="radio"
                  aria-checked={auth === 'password'}
                  className={auth === 'password' ? 'is-active' : undefined}
                  onClick={() => setAuth('password')}
                >
                  Password
                </button>
                <button
                  type="button"
                  role="radio"
                  aria-checked={auth === 'key'}
                  className={auth === 'key' ? 'is-active' : undefined}
                  onClick={() => setAuth('key')}
                >
                  Private key
                </button>
              </div>

              {auth === 'password' ? (
                <label className="field field--full">
                  <span className="field__label">Password</span>
                  <input
                    type="password"
                    value={password}
                    onChange={(e) => setPassword(e.target.value)}
                    ref={secretRef}
                    autoComplete="current-password"
                  />
                </label>
              ) : (
                <>
                  <label className="field field--full">
                    <span className="field__label">Private key</span>
                    <textarea
                      rows={5}
                      value={privateKey}
                      onChange={(e) => setPrivateKey(e.target.value)}
                      ref={secretRef}
                      placeholder="-----BEGIN OPENSSH PRIVATE KEY-----"
                      spellCheck={false}
                      className="mono"
                    />
                  </label>
                  <label className="file-pick field--full">
                    <input type="file" onChange={(e) => loadKeyFile(e.target.files?.[0])} />
                    <span>Load from file…</span>
                  </label>
                  <label className="field field--full">
                    <span className="field__label">Passphrase</span>
                    <input
                      type="password"
                      value={passphrase}
                      onChange={(e) => setPassphrase(e.target.value)}
                      placeholder="Only if the key is encrypted"
                      autoComplete="off"
                    />
                  </label>
                </>
              )}
            </>
          )}

          {error && <p className="alert field--full">{error}</p>}

          <button
            type="submit"
            ref={submitRef}
            className="btn btn--primary field--full"
            disabled={pending || !canSubmit}
          >
            {pending ? 'Connecting…' : 'Connect'}
          </button>
        </form>
      </div>

      {history.length > 0 && (
        <div className="card">
          <div className="panel-head">
            <h2 className="card__title">Recent connections</h2>
            <button type="button" className="btn btn--link" onClick={() => updateHistory([])}>
              Clear all
            </button>
          </div>
          <ul className="panel-list">
            {history.map((entry) => {
              const id = formatAddress(entry);
              const selected = targetId === id;
              return (
                // The whole row applies the address; its text part is the
                // button, so it is reachable by keyboard too.
                <li
                  key={id}
                  className={`is-clickable${selected ? ' is-selected' : ''}`}
                  onClick={() => pickEntry(entry)}
                >
                  <button
                    type="button"
                    className="panel-list__main panel-list__main--button"
                    title={[entry.uname, entry.fingerprint].filter(Boolean).join('\n') || undefined}
                  >
                    <span className="strong mono ellipsis">{id}</span>
                    <span className="muted small">
                      {entry.auth === 'key'
                        ? 'Private key'
                        : entry.auth === 'password'
                          ? 'Password'
                          : 'No password'}{' '}
                      · {formatAgo(entry.lastUsed)}
                    </span>
                  </button>
                  <div className="panel-list__actions">
                    <button
                      type="button"
                      className="btn btn--ghost btn--danger"
                      onClick={(e) => {
                        e.stopPropagation();
                        updateHistory(history.filter((h) => formatAddress(h) !== id));
                      }}
                      aria-label={`Remove ${id} from recent connections`}
                    >
                      Remove
                    </button>
                  </div>
                </li>
              );
            })}
          </ul>
        </div>
      )}
    </section>
  );
}
