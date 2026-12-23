import type { ReactNode } from 'react';
import type { ConnectResponse } from '../types';
import { FIXED_ENDPOINT } from '../lib/endpoint';
import { BASE_URL, MAIN_URL, SHOW_HOME } from '../lib/urls';
import { TermTooltip } from './TermTooltip';

interface LayoutProps {
  /** Shows the way back to the process list in the header. */
  listButton?: boolean;
  /** Tabs to related pages, in a panel above the content. */
  tabs?: ReactNode;
  connection: ConnectResponse | null;
  /** Extra controls at the end of the header, shown while connected. */
  actions?: ReactNode;
  wide: boolean;
  children: ReactNode;
}

/** Header, main column and footer shared by the process list and process pages. */
export function Layout({ listButton = false, tabs, connection, actions, wide, children }: LayoutProps) {
  return (
    <div className="app">
      <header className="app-header">
        <div className="header-start">
          <a className="brand" href={MAIN_URL}>
            <img src={`${BASE_URL}favicon.svg`} alt="" width={28} height={28} />
            <span>Smaps Tracker</span>
          </a>
          {SHOW_HOME && (
            <a className="header-link" href="/">
              Home
            </a>
          )}
          {/* A button, not a link: opened in a new tab, the list would lack this tab's session. */}
          {listButton && (
            <button type="button" className="btn btn--ghost" onClick={() => window.location.assign(MAIN_URL)}>
              Process list
            </button>
          )}
        </div>
        {connection && (
          <div className="header-end">
            <span className="connection" title={`${connection.uname}\n${connection.hostkey_type} ${connection.fingerprint}`}>
              <span className="live-dot" aria-hidden="true" />
              {/* A fixed endpoint keeps its address out of the header. */}
              {FIXED_ENDPOINT ? (
                <span>Connected</span>
              ) : (
                <span className="mono">
                  {connection.user}@{connection.host}
                  {connection.port !== 22 ? `:${connection.port}` : ''}
                </span>
              )}
            </span>
            {actions}
          </div>
        )}
      </header>

      <main className={wide ? 'container container--wide' : 'container'}>
        {connection && (
          <p className="host-line muted small">
            <span className="mono">{connection.uname}</span>
          </p>
        )}
        {tabs}
        {children}
      </main>

      <TermTooltip />

      <footer className="site-footer">
        <span>
          Copyright © 2026 · MIT ·{' '}
          <a href={__HOMEPAGE__} target="_blank" rel="noopener noreferrer">
            GitHub
          </a>
        </span>
      </footer>
    </div>
  );
}
