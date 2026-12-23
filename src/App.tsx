import { useCallback, useEffect, useState } from 'react';
import { connect, disconnect } from './api';
import type { ConnectResponse } from './types';
import { FIXED_ENDPOINT, RECONNECT_MS } from './lib/endpoint';
import { ConnectPanel } from './components/ConnectPanel';
import { ProcessList } from './components/ProcessList';
import { Layout } from './components/Layout';
import { loadConnection, saveConnection } from './lib/handoff';

export function App() {
  const [connection, setConnection] = useState<ConnectResponse | null>(loadConnection);
  const [notice, setNotice] = useState<string | null>(null);

  // With a fixed endpoint there is no connect form: the app connects by itself
  // and again whenever the session is gone, retrying every RECONNECT_MS.
  const [connecting, setConnecting] = useState(FIXED_ENDPOINT !== null);
  const [connectError, setConnectError] = useState<string | null>(null);
  /** Bumped by "Retry now" to restart the attempt loop without waiting. */
  const [retryToken, setRetryToken] = useState(0);

  // For the process page, and for this one when coming back from it.
  useEffect(() => saveConnection(connection), [connection]);

  useEffect(() => {
    if (FIXED_ENDPOINT === null || connection !== null) return;
    const { host, port, user } = FIXED_ENDPOINT;
    let cancelled = false;
    let timer = 0;
    const attempt = async () => {
      setConnecting(true);
      try {
        const response = await connect({ host, port, user });
        if (cancelled) {
          // Superseded (unmounted, or "Retry now"): do not leak the session.
          disconnect(response.session).catch(() => {});
          return;
        }
        setConnectError(null);
        setNotice(null);
        setConnection(response);
      } catch (err) {
        if (cancelled) return;
        setConnectError(err instanceof Error ? err.message : String(err));
        timer = window.setTimeout(attempt, RECONNECT_MS);
      } finally {
        if (!cancelled) setConnecting(false);
      }
    };
    void attempt();
    return () => {
      cancelled = true;
      window.clearTimeout(timer);
    };
  }, [connection, retryToken]);

  const onSessionLost = useCallback((message: string) => {
    setConnection(null);
    setNotice(`The SSH session ended: ${message}`);
  }, []);

  async function onDisconnect() {
    if (!connection) return;
    const session = connection.session;
    setConnection(null);
    setNotice(null);
    try {
      await disconnect(session);
    } catch {
      /* the session is gone either way */
    }
  }

  return (
    <Layout
      connection={connection}
      wide={connection !== null || FIXED_ENDPOINT !== null}
      actions={
        // A fixed endpoint would only be connected to again.
        FIXED_ENDPOINT === null && (
          <button type="button" className="btn btn--ghost" onClick={onDisconnect}>
            Disconnect
          </button>
        )
      }
    >
      {!connection && FIXED_ENDPOINT ? (
        <ProcessList
          session={null}
          blocked={
            <p className={connecting ? 'alert alert--info' : 'alert'}>
              {connecting
                ? 'Connecting…'
                : `${connectError ?? notice}. Retrying every ${RECONNECT_MS / 1000} s.`}{' '}
              {!connecting && (
                <button type="button" className="btn btn--link" onClick={() => setRetryToken((t) => t + 1)}>
                  Retry now
                </button>
              )}
            </p>
          }
          onSessionLost={onSessionLost}
        />
      ) : !connection ? (
        <ConnectPanel
          notice={notice}
          onConnected={(c) => {
            setNotice(null);
            setConnection(c);
          }}
        />
      ) : (
        <ProcessList
          key={connection.session}
          session={connection.session}
          onSessionLost={onSessionLost}
        />
      )}
    </Layout>
  );
}
