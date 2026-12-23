import { useEffect, useMemo, useState } from 'react';
import { ApiError, processTree } from '../api';
import type { ProcessInfo, TreeProcess, TreeResponse } from '../types';
import { RECONNECT_MS } from '../lib/endpoint';
import { cpuUsage, formatPercent, type CpuUsage } from '../lib/cpu';
import { formatClock, formatKb } from '../lib/memory';
import { sleep } from '../lib/sleep';
import { ProcessLink, useProcessLinks } from './ProcessLink';
import { LineChart, type ChartSeries } from './LineChart';

const LIVE_LIMIT = 900;
const INTERVALS = [1000, 2000, 5000, 10000, 30000];

interface TreePanelProps {
  session: string;
  process: ProcessInfo;
  /** Opens a new session, passed back as `session`; absent when that needs the user's credentials. */
  reconnect?: () => Promise<void>;
}

/** PSS adds up across processes; RSS, which counts shared pages in each, stands in where PSS is unreadable. */
function systemKb(p: TreeProcess): number {
  return p.pss_kb ?? p.rss_kb ?? 0;
}

/** Undefined where the process's GPU use cannot be read. */
function gpuKb(p: TreeProcess): number | undefined {
  return p.gpu_vram_kb === undefined ? undefined : p.gpu_vram_kb + (p.gpu_system_kb ?? 0);
}

/** As the process page takes it. User processes have no kernel threads below them. */
function toProcessInfo(p: TreeProcess): ProcessInfo {
  return { ...p, kernel_thread: false };
}

function totalKb(p: TreeProcess): number {
  return systemKb(p) + (gpuKb(p) ?? 0) + (p.buffers_kb ?? 0);
}

interface Totals {
  time: number;
  /** Percent of one core; undefined until there are two samples to compare. */
  cpu?: number;
  system: number;
  vram: number;
  gpuSystem: number;
  buffers: number;
  total: number;
  swap: number;
  count: number;
}

function sumTree(tree: TreeResponse, cpu: CpuUsage | null): Totals {
  const totals: Totals = { time: tree.time, cpu: cpu?.total, system: 0, vram: 0, gpuSystem: 0, buffers: 0, total: 0, swap: 0, count: tree.processes.length };
  for (const p of tree.processes) {
    totals.system += systemKb(p);
    totals.vram += p.gpu_vram_kb ?? 0;
    totals.gpuSystem += p.gpu_system_kb ?? 0;
    totals.buffers += p.buffers_kb ?? 0;
    totals.total += totalKb(p);
    totals.swap += p.swap_kb ?? 0;
  }
  return totals;
}

/** Parents before children, each level's largest total first. */
function treeRows(tree: TreeResponse): { process: TreeProcess; depth: number }[] {
  const pids = new Set(tree.processes.map((p) => p.pid));
  const children = new Map<number, TreeProcess[]>();
  const roots: TreeProcess[] = [];
  for (const p of tree.processes) {
    if (p.pid === tree.pid || !pids.has(p.ppid)) roots.push(p);
    else children.set(p.ppid, [...(children.get(p.ppid) ?? []), p]);
  }
  const rows: { process: TreeProcess; depth: number }[] = [];
  const walk = (list: TreeProcess[], depth: number) => {
    for (const p of [...list].sort((a, b) => totalKb(b) - totalKb(a) || a.pid - b.pid)) {
      rows.push({ process: p, depth });
      walk(children.get(p.pid) ?? [], depth + 1);
    }
  };
  walk(roots, 0);
  return rows;
}

export function TreePanel({ session, process, reconnect }: TreePanelProps) {
  const [tracking, setTracking] = useState(true);
  const [intervalMs, setIntervalMs] = useState(2000);
  const [latest, setLatest] = useState<TreeResponse | null>(null);
  const [cpu, setCpu] = useState<CpuUsage | null>(null);
  const [history, setHistory] = useState<Totals[]>([]);
  const [error, setError] = useState<string | null>(null);

  useEffect(() => {
    if (!tracking) return;
    const signal = { cancelled: false };

    (async () => {
      let previous: TreeResponse | null = null;
      while (!signal.cancelled) {
        const started = Date.now();
        try {
          const tree = await processTree(session, process.pid);
          if (signal.cancelled) break;
          setError(null);
          const usage = cpuUsage(previous, tree);
          previous = tree;
          setLatest(tree);
          setCpu(usage);
          setHistory((prev) => [...prev.slice(-(LIVE_LIMIT - 1)), sumTree(tree, usage)]);
        } catch (err) {
          if (signal.cancelled) break;
          if (err instanceof ApiError && err.sessionLost) {
            if (!reconnect) {
              setTracking(false);
              setError(`The SSH session ended: ${err.message}. To track further, reopen the process from the list.`);
              return;
            }
            setError(`The SSH session ended: ${err.message}. Reconnecting…`);
            try {
              await reconnect();
              return; // the new `session` restarts this loop
            } catch {
              await sleep(RECONNECT_MS, signal);
              continue;
            }
          }
          setError(err instanceof Error ? err.message : String(err));
          // The process is gone: nothing more will come of polling.
          if (err instanceof ApiError && err.status === 412) {
            setTracking(false);
            return;
          }
        }
        await sleep(Math.max(0, intervalMs - (Date.now() - started)), signal);
      }
    })();

    return () => {
      signal.cancelled = true;
    };
  }, [tracking, intervalMs, session, process.pid]); // eslint-disable-line react-hooks/exhaustive-deps

  const rows = useMemo(() => (latest ? treeRows(latest) : []), [latest]);
  useProcessLinks(useMemo(() => (latest?.processes ?? []).map(toProcessInfo), [latest]));

  const totals = history[history.length - 1];

  // Without a source the figure is unknown, not zero.
  const gpuReported = latest !== null && latest.gpu_sources.length > 0;
  const buffersReported = latest?.processes.some((p) => p.buffers_kb !== undefined) ?? false;
  const totalParts = ['System', ...(gpuReported ? ['GPU'] : []), ...(buffersReported ? ['buffers'] : [])];
  const gpuTotal = totals ? totals.vram + totals.gpuSystem : 0;
  const noPss = latest?.processes.filter((p) => p.pss_kb === undefined && p.rss_kb !== undefined).length ?? 0;
  const noGpu = gpuReported ? latest.processes.filter((p) => gpuKb(p) === undefined).length : 0;

  const times = useMemo(() => history.map((t) => t.time), [history]);
  const series = useMemo<ChartSeries[]>(() => {
    const system: ChartSeries = {
      key: 'system',
      label: 'System',
      color: 'var(--series-1)',
      values: history.map((t) => t.system),
    };
    const parts = [system];
    if (gpuReported) {
      parts.push({ key: 'gpu', label: 'GPU', color: 'var(--series-2)', values: history.map((t) => t.vram + t.gpuSystem) });
    }
    if (buffersReported) {
      parts.push({ key: 'buffers', label: 'Buffers', color: 'var(--series-4)', values: history.map((t) => t.buffers) });
    }
    if (parts.length === 1) return parts;
    return [
      { key: 'total', label: 'Total', color: 'var(--series-3)', values: history.map((t) => t.total) },
      ...parts,
    ];
  }, [history, gpuReported, buffersReported]);

  const cpuHistory = useMemo(() => history.filter((t) => t.cpu !== undefined), [history]);
  const cpuTimes = useMemo(() => cpuHistory.map((t) => t.time), [cpuHistory]);
  const cpuSeries = useMemo<ChartSeries[]>(
    () => [{ key: 'cpu', label: 'CPU', color: 'var(--series-1)', values: cpuHistory.map((t) => t.cpu ?? 0) }],
    [cpuHistory],
  );

  const stats: { label: string; value: string; hint?: string }[] = totals
    ? [
        {
          label: 'CPU',
          value: formatPercent(totals.cpu),
          hint: '100% = one core',
        },
        {
          label: 'Total memory',
          value: formatKb(totals.total),
          hint: totalParts.length > 1 ? totalParts.join(' + ') : 'System only',
        },
        { label: 'System memory', value: formatKb(totals.system), hint: noPss === 0 ? 'PSS' : 'PSS, partly RSS' },
        {
          label: 'GPU memory',
          value: gpuReported ? formatKb(gpuTotal) : 'Not reported',
          hint: !gpuReported ? undefined : totals.vram > 0 ? `${formatKb(totals.vram)} in VRAM` : 'In system RAM',
        },
        ...(buffersReported
          ? [{ label: 'Graphics buffers', value: formatKb(totals.buffers), hint: 'ION / dma-buf' }]
          : []),
        { label: 'Swap', value: formatKb(totals.swap), hint: 'Not in total' },
        { label: 'Processes', value: String(totals.count), hint: `${totals.count - 1} below ${process.name}` },
      ]
    : [];

  return (
    <>
      <section className="card">
        <div className="toolbar">
          <div className="toolbar__title">
            <h2 className="card__title">
              {process.name} <span className="muted">PID {process.pid} and all child processes</span>
            </h2>
            <div className="muted small mono ellipsis" title={process.cmdline}>
              {process.cmdline || `[${process.name}]`}
            </div>
          </div>
        </div>

        <div className="toolbar toolbar--controls">
          <button
            type="button"
            className={`btn ${tracking ? 'btn--secondary' : 'btn--accent'}`}
            onClick={() => setTracking((on) => !on)}
          >
            {tracking ? '■ Stop tracking' : '▶ Start tracking'}
          </button>
          <label className="inline-field">
            <span>Every</span>
            <select value={intervalMs} onChange={(e) => setIntervalMs(Number(e.target.value))}>
              {INTERVALS.map((ms) => (
                <option key={ms} value={ms}>
                  {ms / 1000} s
                </option>
              ))}
            </select>
          </label>
          <span className="muted small toolbar__end">
            {tracking ? <span className="live-dot" aria-hidden="true" /> : null}
            {latest
              ? `Last sample ${formatClock(latest.time)} · read in ${latest.elapsed_ms} ms`
              : tracking
                ? 'Sampling…'
                : 'Not tracking'}
          </span>
        </div>

        {error && <p className="alert">{error}</p>}

        <div className="stats">
          {stats.map((s) => (
            <div key={s.label} className="stat">
              <div className="stat__label">{s.label}</div>
              <div className="stat__value">{s.value}</div>
              {s.hint && <div className="stat__hint">{s.hint}</div>}
            </div>
          ))}
        </div>

        {latest && !gpuReported && (
          <p className="alert alert--info">
            No GPU memory figures for these processes: either none of them uses the GPU, its driver does not report
            memory per process{latest.gpu_host_kb !== undefined && ' (only the total for the host)'}, or reading it needs root.
          </p>
        )}
        {latest?.truncated && (
          <p className="alert alert--info">Only the first {latest.processes.length} processes are counted.</p>
        )}
        {(noPss > 0 || noGpu > 0) && (
          <p className="muted small">
            {noPss > 0 && `RSS stands in where PSS is not readable (processes: ${noPss}). `}
            {noGpu > 0 && `GPU memory that is not readable is not counted (processes: ${noGpu}). `}
            Connect as root, or as their user, to read everything.
          </p>
        )}

        <h3 className="section-title">CPU, whole tree</h3>
        <LineChart
          times={cpuTimes}
          series={cpuSeries}
          unit="percent"
          height={180}
          label={`CPU use of ${process.name} and its child processes over time`}
        />

        <h3 className="section-title">Memory, whole tree</h3>
        <LineChart times={times} series={series} label={`Memory of ${process.name} and its child processes over time`} />
      </section>

      <section className="card">
        <h2 className="card__title">Processes</h2>
        <p className="muted small">
          System memory is PSS, which splits shared pages between the processes using them, so the rows add up. CPU
          is the average since the previous sample; 100% is one core. Select a row to track that process alone.
        </p>
        <div className="table-wrap table-wrap--full table-wrap--wide">
          <table className="table table--hover">
            <thead>
              <tr>
                <th className="num">PID</th>
                <th>Name</th>
                <th className="num">CPU</th>
                <th className="num">System</th>
                <th className="num">GPU</th>
                {buffersReported && <th className="num">Buffers</th>}
                <th className="num">Total</th>
                <th className="num">Swap</th>
                <th className="num">RSS</th>
                <th className="num">Threads</th>
                <th>Command</th>
              </tr>
            </thead>
            <tbody>
              {totals && (
                <tr className="tree-total">
                  <td />
                  <td className="strong">All {totals.count} processes</td>
                  <td className="num mono">{formatPercent(totals.cpu)}</td>
                  <td className="num mono">{formatKb(totals.system)}</td>
                  <td className="num mono">{gpuReported ? formatKb(gpuTotal) : '—'}</td>
                  {buffersReported && <td className="num mono">{formatKb(totals.buffers)}</td>}
                  <td className="num mono">{formatKb(totals.total)}</td>
                  <td className="num mono">{totals.swap ? formatKb(totals.swap) : '—'}</td>
                  <td />
                  <td className="num mono">{latest?.processes.reduce((n, p) => n + p.threads, 0)}</td>
                  <td />
                </tr>
              )}
              {rows.map(({ process: p, depth }) => (
                <tr key={p.pid}>
                  <td className="num mono">{p.pid}</td>
                  <td className="strong">
                    <span style={{ paddingLeft: depth * 16 }}>
                      <ProcessLink process={toProcessInfo(p)} />
                    </span>
                  </td>
                  <td className="num mono">{formatPercent(cpu?.processes.get(p.pid))}</td>
                  <td className="num mono">{formatKb(systemKb(p))}</td>
                  <td className="num mono">{gpuReported ? formatKb(gpuKb(p)) : '—'}</td>
                  {buffersReported && <td className="num mono">{formatKb(p.buffers_kb)}</td>}
                  <td className="num mono">{formatKb(totalKb(p))}</td>
                  <td className="num mono">{p.swap_kb ? formatKb(p.swap_kb) : '—'}</td>
                  <td className="num mono">{formatKb(p.rss_kb)}</td>
                  <td className="num mono">{p.threads}</td>
                  <td className="cmdline mono">
                    {p.cmdline || <span className="muted">[{p.name}]</span>}
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      </section>
    </>
  );
}
