import { useCallback, useEffect, useMemo, useRef, useState, type ReactNode } from 'react';
import { ApiError, listProcesses } from '../api';
import type { ProcessInfo } from '../types';
import { formatClock, formatKb } from '../lib/memory';
import { ProcessLink, useProcessLinks } from './ProcessLink';

type SortKey = 'pid' | 'name' | 'user' | 'rss_kb' | 'swap_kb' | 'gpu_kb' | 'threads' | 'tree_rss_kb';

/** One table row: a process, and where it sits in the tree when the tree is shown. */
interface Row {
  process: ProcessInfo;
  depth: number;
  hasChildren: boolean;
  /** RSS of the process and every descendant listed; shared pages count once per process. */
  treeRssKb: number;
  /** Shown only as an ancestor of a filter match. */
  context: boolean;
}

/** Whether the list is shown as a tree, and only with GPU users; remembered per browser. */
const TREE_KEY = 'smapstrack.processTree';
const GPU_ONLY_KEY = 'smapstrack.gpuOnly';

function loadFlag(key: string): boolean {
  try {
    return localStorage.getItem(key) === '1';
  } catch {
    return false;
  }
}

function saveFlag(key: string, on: boolean) {
  try {
    localStorage.setItem(key, on ? '1' : '0');
  } catch {
    /* storage unavailable — ignore */
  }
}

/** Rendering thousands of rows makes typing in the filter sluggish; the filter narrows it down. */
const ROW_LIMIT = 400;

/** Auto-refresh choices, ms; 0 is off. Listing over SSH takes a second or more, so no faster than 2 s. */
const AUTO_REFRESH = [0, 2000, 5000, 10000, 30000];
const AUTO_REFRESH_DEFAULT = 5000;

function formatInterval(ms: number): string {
  return ms === 0 ? 'Off' : `${ms / 1000} s`;
}

interface ProcessListProps {
  /** Null blocks the list: nothing is listed and the controls are disabled. */
  session: string | null;
  /** Shown in place of the rows while blocked, e.g. why there is no session. */
  blocked?: ReactNode;
  onSessionLost: (message: string) => void;
}

export function ProcessList({ session, blocked, onSessionLost }: ProcessListProps) {
  const [processes, setProcesses] = useState<ProcessInfo[]>([]);
  const [fetchedAt, setFetchedAt] = useState<number | null>(null);
  /** A Refresh click (or the first load) in flight: the button shows it. */
  const [pending, setPending] = useState(false);
  /** An automatic refresh in flight: only the status line mentions it. */
  const [updating, setUpdating] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [autoRefreshMs, setAutoRefreshMs] = useState(AUTO_REFRESH_DEFAULT);
  /** Keeps a click and the timer from listing at the same time. */
  const inFlight = useRef(false);

  const [filter, setFilter] = useState('');
  const [showKernel, setShowKernel] = useState(false);
  const [sortKey, setSortKey] = useState<SortKey>('rss_kb');
  const [sortDesc, setSortDesc] = useState(true);
  const [tree, setTree] = useState(() => loadFlag(TREE_KEY));
  const [gpuOnlyChosen, setGpuOnlyChosen] = useState(() => loadFlag(GPU_ONLY_KEY));
  /** Whether the target tells GPU memory per process at all. */
  const [gpuReported, setGpuReported] = useState(false);
  const gpuOnly = gpuOnlyChosen && gpuReported;
  /** PIDs whose children are hidden in the tree. */
  const [collapsed, setCollapsed] = useState<ReadonlySet<number>>(() => new Set());

  useProcessLinks(processes);

  /** Lists the processes again; a failed automatic refresh keeps the rows already shown. */
  const refresh = useCallback(
    async (automatic: boolean) => {
      if (session === null || inFlight.current) return;
      inFlight.current = true;
      (automatic ? setUpdating : setPending)(true);
      try {
        const response = await listProcesses(session);
        setProcesses(response.processes);
        setGpuReported((response.gpu?.sources.length ?? 0) > 0);
        setFetchedAt(response.time);
        setError(null);
      } catch (err) {
        if (err instanceof ApiError && err.sessionLost) {
          onSessionLost(err.message);
          return;
        }
        setError(err instanceof Error ? err.message : String(err));
      } finally {
        inFlight.current = false;
        (automatic ? setUpdating : setPending)(false);
      }
    },
    [session, onSessionLost],
  );

  useEffect(() => {
    void refresh(false);
  }, [refresh]);

  // Keeps the list current. Each wait starts once the previous listing is
  // done, and a hidden tab (such as behind a process's own tab) skips
  // its turn.
  useEffect(() => {
    if (autoRefreshMs === 0 || session === null) return;
    let cancelled = false;
    let timer = 0;
    const tick = async () => {
      if (cancelled) return;
      if (!document.hidden) await refresh(true);
      if (!cancelled) timer = window.setTimeout(tick, autoRefreshMs);
    };
    timer = window.setTimeout(tick, autoRefreshMs);
    return () => {
      cancelled = true;
      window.clearTimeout(timer);
    };
  }, [autoRefreshMs, session, refresh]);

  const { visible, parents, subtree } = useMemo(() => {
    const needle = filter.trim().toLowerCase();
    const usesGpu = (p: ProcessInfo) => !gpuOnly || (p.gpu_kb ?? 0) > 0;
    const matchesText = (p: ProcessInfo) =>
      !needle ||
      String(p.pid) === needle ||
      p.name.toLowerCase().includes(needle) ||
      p.cmdline.toLowerCase().includes(needle) ||
      (p.user ?? '').toLowerCase().includes(needle);
    const matches = (p: ProcessInfo) => usesGpu(p) && matchesText(p);
    const listed = processes.filter((p) => showKernel || !p.kernel_thread);

    // Parent → children among the listed processes; a process whose parent is
    // not listed (PID 1, kthreadd, or a hidden kernel thread's child) is a root.
    const byPid = new Map(listed.map((p) => [p.pid, p]));
    const children = new Map<number, ProcessInfo[]>();
    const roots: ProcessInfo[] = [];
    for (const p of listed) {
      if (p.ppid !== p.pid && byPid.has(p.ppid)) {
        const siblings = children.get(p.ppid);
        if (siblings) siblings.push(p);
        else children.set(p.ppid, [p]);
      } else {
        roots.push(p);
      }
    }

    const treeRss = new Map<number, number>();
    const sumTree = (p: ProcessInfo): number => {
      const known = treeRss.get(p.pid);
      if (known !== undefined) return known;
      treeRss.set(p.pid, 0); // guards against a ppid cycle from a racy listing
      let sum = p.rss_kb ?? 0;
      for (const child of children.get(p.pid) ?? []) sum += sumTree(child);
      treeRss.set(p.pid, sum);
      return sum;
    };
    listed.forEach(sumTree);

    const dir = sortDesc ? -1 : 1;
    const compare = (a: ProcessInfo, b: ProcessInfo) => {
      const value = (p: ProcessInfo) =>
        sortKey === 'tree_rss_kb' ? (treeRss.get(p.pid) ?? 0) : (p[sortKey] ?? (sortKey === 'user' ? '' : -1));
      const av = value(a);
      const bv = value(b);
      if (typeof av === 'string' || typeof bv === 'string') return String(av).localeCompare(String(bv)) * dir;
      return (av - bv) * dir || a.pid - b.pid;
    };
    const row = (process: ProcessInfo, depth: number, context: boolean): Row => ({
      process,
      depth,
      hasChildren: children.has(process.pid),
      treeRssKb: treeRss.get(process.pid) ?? 0,
      context,
    });

    if (!tree) {
      const rows = listed.filter(matches).sort(compare);
      return { visible: rows.map((p) => row(p, 0, false)), parents: children, subtree: false };
    }

    // A PID shows that process at the top with everything it started below it.
    const subtreeRoot = /^\d+$/.test(needle) ? byPid.get(Number(needle)) : undefined;
    const rows: Row[] = [];
    const seen = new Set<number>();
    const walk = (list: ProcessInfo[], depth: number, keep: Set<number> | null) => {
      for (const p of [...list].sort(compare)) {
        if (seen.has(p.pid) || (keep && !keep.has(p.pid))) continue;
        seen.add(p.pid);
        rows.push(row(p, depth, keep !== null && !(subtreeRoot ? usesGpu(p) : matches(p))));
        if (keep || !collapsed.has(p.pid)) walk(children.get(p.pid) ?? [], depth + 1, keep);
      }
    };

    if (subtreeRoot) {
      let users: Set<number> | null = null;
      if (gpuOnly) {
        // The GPU users below it, each with the processes in between.
        users = new Set();
        for (const p of listed) {
          if (!usesGpu(p)) continue;
          const path: number[] = [];
          for (let q: ProcessInfo | undefined = p; q && !path.includes(q.pid); q = byPid.get(q.ppid)) {
            path.push(q.pid);
            if (q === subtreeRoot) {
              for (const pid of path) users.add(pid);
              break;
            }
          }
        }
      }
      walk([subtreeRoot], 0, users);
      return { visible: rows, parents: children, subtree: true };
    }

    // Other filters keep each match together with its ancestors, and open them.
    let keep: Set<number> | null = null;
    if (needle || gpuOnly) {
      keep = new Set();
      for (const p of listed) {
        if (!matches(p)) continue;
        for (let q: ProcessInfo | undefined = p; q && !keep.has(q.pid); q = byPid.get(q.ppid)) keep.add(q.pid);
      }
    }
    walk(roots, 0, keep);
    return { visible: rows, parents: children, subtree: false };
  }, [processes, filter, showKernel, gpuOnly, sortKey, sortDesc, tree, collapsed]);

  function toggleTree(on: boolean) {
    setTree(on);
    saveFlag(TREE_KEY, on);
    if (!on && sortKey === 'tree_rss_kb') setSortKey('rss_kb');
  }

  function setCollapsedPid(pid: number, hide: boolean) {
    setCollapsed((current) => {
      if (current.has(pid) === hide) return current;
      const next = new Set(current);
      if (hide) next.add(pid);
      else next.delete(pid);
      return next;
    });
  }

  function sortBy(key: SortKey) {
    if (key === sortKey) {
      setSortDesc((d) => !d);
    } else {
      setSortKey(key);
      // Sizes read best largest-first, names and ids from the top of the alphabet.
      setSortDesc(key === 'rss_kb' || key === 'swap_kb' || key === 'gpu_kb' || key === 'threads' || key === 'tree_rss_kb');
    }
  }

  function header(key: SortKey, label: string, numeric = false, title?: string) {
    const active = key === sortKey;
    return (
      <th className={numeric ? 'num' : undefined} title={title} aria-sort={active ? (sortDesc ? 'descending' : 'ascending') : 'none'}>
        <button type="button" className="th-sort" onClick={() => sortBy(key)}>
          {label}
          <span className="th-sort__arrow" aria-hidden="true">
            {active ? (sortDesc ? '▾' : '▴') : ''}
          </span>
        </button>
      </th>
    );
  }

  const isBlocked = session === null;

  return (
    <section className="card" aria-busy={isBlocked}>
      {/* A disabled fieldset disables every control in the toolbar at once. */}
      <fieldset className="toolbar" disabled={isBlocked}>
        <h2 className="card__title">Processes</h2>
        <input
          type="search"
          className="toolbar__search"
          placeholder="Filter by name, command, user or PID"
          value={filter}
          onChange={(e) => setFilter(e.target.value)}
          aria-label="Filter processes"
        />
        <label className="check">
          <input type="checkbox" checked={showKernel} onChange={(e) => setShowKernel(e.target.checked)} />
          <span>Kernel threads</span>
        </label>
        <label className="check">
          <input type="checkbox" checked={tree} onChange={(e) => toggleTree(e.target.checked)} />
          <span>Tree</span>
        </label>
        <label
          className="check"
          title={
            gpuReported || fetchedAt === null
              ? 'Show only processes that hold GPU memory'
              : 'This target reports no GPU memory per process (it may need root)'
          }
        >
          <input
            type="checkbox"
            checked={gpuOnly}
            disabled={!gpuReported}
            onChange={(e) => {
              setGpuOnlyChosen(e.target.checked);
              saveFlag(GPU_ONLY_KEY, e.target.checked);
            }}
          />
          <span>GPU only</span>
        </label>
        <label className="inline-field">
          <span>Auto-refresh</span>
          <select value={autoRefreshMs} onChange={(e) => setAutoRefreshMs(Number(e.target.value))}>
            {AUTO_REFRESH.map((ms) => (
              <option key={ms} value={ms}>
                {formatInterval(ms)}
              </option>
            ))}
          </select>
        </label>
        <button type="button" className="btn btn--secondary" onClick={() => void refresh(false)} disabled={pending}>
          {pending ? 'Refreshing…' : 'Refresh'}
        </button>
      </fieldset>

      {isBlocked && blocked}
      {!isBlocked && error && <p className="alert">{error}</p>}

      <p className="muted small">
        {fetchedAt !== null
          ? `${visible.length} of ${processes.length} processes${tree ? ' shown' : ''} · listed at ${formatClock(fetchedAt)}`
          : pending
            ? 'Listing processes…'
            : ''}
        {fetchedAt !== null && (updating ? ' · updating…' : autoRefreshMs > 0 ? ` · updates every ${formatInterval(autoRefreshMs)}` : '')}
        {visible.length > ROW_LIMIT && ` · showing the first ${ROW_LIMIT}, filter to narrow down`}
        {tree && fetchedAt !== null && !gpuOnly && (!filter.trim() || subtree) && (
          <>
            {' · '}
            <button type="button" className="btn btn--link" onClick={() => setCollapsed(new Set())}>
              Expand all
            </button>
            {' · '}
            <button type="button" className="btn btn--link" onClick={() => setCollapsed(new Set(parents.keys()))}>
              Collapse all
            </button>
          </>
        )}
      </p>

      <div className="table-wrap table-wrap--full">
        <table className="table table--hover">
          <thead>
            <tr>
              {header('pid', 'PID', true)}
              {header('name', 'Name')}
              {header('user', 'User')}
              {header('rss_kb', 'RSS', true)}
              {tree &&
                header(
                  'tree_rss_kb',
                  'Tree RSS',
                  true,
                  'RSS of the process and all its descendants. Memory shared between them is counted once per process, so this is an upper bound.',
                )}
              {header('swap_kb', 'Swap', true)}
              {header('gpu_kb', 'GPU', true, 'Memory the GPU driver holds for the process; not part of RSS.')}
              {header('threads', 'Threads', true)}
              <th>Command</th>
            </tr>
          </thead>
          <tbody>
            {!isBlocked &&
              visible.slice(0, ROW_LIMIT).map(({ process: p, depth, hasChildren, treeRssKb, context }) => {
                const open = !collapsed.has(p.pid) || gpuOnly || (filter.trim() !== '' && !subtree);
                return (
                  <tr
                    key={p.pid}
                    className={context ? 'is-context' : undefined}
                    onKeyDown={(e) => {
                      if (tree && hasChildren && (e.key === 'ArrowRight' || e.key === 'ArrowLeft')) {
                        e.preventDefault();
                        setCollapsedPid(p.pid, e.key === 'ArrowLeft');
                      }
                    }}
                  >
                    <td className="num mono">{p.pid}</td>
                    <td className="strong">
                      {tree ? (
                        <span className="tree-name" style={{ paddingLeft: depth * 16 }}>
                          {hasChildren ? (
                            <button
                              type="button"
                              className="tree-toggle"
                              aria-expanded={open}
                              aria-label={`${open ? 'Collapse' : 'Expand'} ${p.name} (${p.pid})`}
                              tabIndex={-1}
                              onClick={(e) => {
                                e.stopPropagation();
                                setCollapsedPid(p.pid, open);
                              }}
                            >
                              {open ? '▾' : '▸'}
                            </button>
                          ) : (
                            <span className="tree-toggle" aria-hidden="true" />
                          )}
                          <ProcessLink process={p} />
                        </span>
                      ) : (
                        <ProcessLink process={p} />
                      )}
                    </td>
                    <td>{p.user ?? p.uid ?? '—'}</td>
                    <td className="num mono">{formatKb(p.rss_kb)}</td>
                    {tree && (
                      <td className="num mono">
                        {hasChildren ? formatKb(treeRssKb) : <span className="muted">{formatKb(treeRssKb)}</span>}
                      </td>
                    )}
                    <td className="num mono">{p.swap_kb ? formatKb(p.swap_kb) : '—'}</td>
                    <td className="num mono">{p.gpu_kb ? formatKb(p.gpu_kb) : '—'}</td>
                    <td className="num mono">{p.threads}</td>
                    <td className="cmdline mono">
                      {p.cmdline || <span className="muted">[{p.name}]</span>}
                    </td>
                  </tr>
                );
              })}
          </tbody>
        </table>
      </div>
    </section>
  );
}
