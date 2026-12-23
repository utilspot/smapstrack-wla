import { useEffect, useState, type ReactNode } from 'react';
import { connect } from '../api';
import type { ProcessInfo } from '../types';
import { FIXED_ENDPOINT } from '../lib/endpoint';
import { cleanUrl, loadHandoff, requestHandoff, saveConnection, saveProcess, type Handoff } from '../lib/handoff';
import { MAIN_URL } from '../lib/urls';
import { Layout } from './Layout';
import { PageTabs, type ProcessPageName } from './PageTabs';

export interface HandoffPageContext extends Handoff {
  /** Opens a new session; absent when that needs the user's credentials. */
  reconnect?: () => Promise<void>;
}

interface HandoffPageProps {
  page: ProcessPageName;
  title: (process: ProcessInfo) => string;
  children: (context: HandoffPageContext) => ReactNode;
}

/** Frame of the pages about one process, chosen on the list page and named by ?pid= in the URL. */
export function HandoffPage({ page, title, children }: HandoffPageProps) {
  const [handoff, setHandoff] = useState(loadHandoff);
  /** A new tab, waiting for the page it was opened from. */
  const [asking, setAsking] = useState(handoff === null);

  useEffect(() => {
    if (handoff) {
      cleanUrl();
      return;
    }
    let cancelled = false;
    void requestHandoff().then((received) => {
      if (cancelled) return;
      if (received) {
        saveConnection(received.connection);
        saveProcess(received.process);
        setHandoff(received);
      }
      setAsking(false);
    });
    return () => {
      cancelled = true;
    };
  }, [handoff]);

  const pageTitle = handoff && title(handoff.process);
  useEffect(() => {
    if (pageTitle) document.title = `${pageTitle} · Smaps Tracker`;
  }, [pageTitle]);

  if (!handoff) {
    return (
      <Layout connection={null} wide={false}>
        {!asking && (
          <p className="alert alert--info">
            No process to track here. Choose one from the <a href={MAIN_URL}>process list</a>.
          </p>
        )}
      </Layout>
    );
  }

  /** Only a fixed endpoint can be connected to again without credentials. */
  async function reconnect() {
    if (!handoff || !FIXED_ENDPOINT) return;
    const { host, port, user } = FIXED_ENDPOINT;
    const connection = await connect({ host, port, user });
    saveConnection(connection);
    setHandoff({ ...handoff, connection });
  }

  return (
    <Layout
      listButton
      tabs={<PageTabs page={page} pid={handoff.process.pid} />}
      connection={handoff.connection}
      wide
    >
      {children({
        ...handoff,
        reconnect: FIXED_ENDPOINT ? reconnect : undefined,
      })}
    </Layout>
  );
}
