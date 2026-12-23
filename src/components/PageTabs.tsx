import { PROCESS_URL, TREE_URL } from '../lib/urls';

export type ProcessPageName = 'process' | 'tree';

/**
 * On the pages about one process: over to the other page.
 * Buttons, not links: a link opened in a new tab would arrive there without
 * this tab's session.
 */
export function PageTabs({ page, pid }: { page: ProcessPageName; pid: number }) {
  const tabs = [
    { label: 'Process', url: `${PROCESS_URL}?pid=${pid}`, current: page === 'process' },
    { label: 'Process tree', url: `${TREE_URL}?pid=${pid}`, current: page === 'tree' },
  ];
  return (
    <nav className="page-tabs" aria-label="Pages">
      {tabs.map((tab) => (
        <button
          key={tab.label}
          type="button"
          className="page-tab"
          aria-current={tab.current ? 'page' : undefined}
          onClick={() => {
            if (!tab.current) window.location.assign(tab.url);
          }}
        >
          {tab.label}
        </button>
      ))}
    </nav>
  );
}
