import type { TreeProcess, TreeResponse } from '../types';

/** CPU use between two samples, in percent of one core, as top shows it. */
export interface CpuUsage {
  /** By PID; a process without figures is missing. */
  processes: Map<number, number>;
  total: number;
}

/**
 * CPU time spent since `prev`, over the time passed on the target. Its uptime
 * is the clock, as idle time in /proc/stat is unreliable on some kernels.
 */
export function cpuUsage(prev: TreeResponse | null, next: TreeResponse): CpuUsage | null {
  if (prev?.uptime_ms === undefined || next.uptime_ms === undefined) return null;
  const since = prev.uptime_ms;
  const elapsed = next.uptime_ms - since;
  if (elapsed <= 0) return null; // rebooted
  const percent = (ms: number) => (Math.max(0, ms) / elapsed) * 100;

  const before = new Map(prev.processes.map((p) => [p.pid, p]));
  /** CPU time at `prev`; 0 for a process started since, undefined when unknown. */
  const base = (p: TreeProcess) => {
    const old = before.get(p.pid);
    if (old?.cpu_ms !== undefined && old.start_ms === p.start_ms) return old.cpu_ms;
    return p.start_ms !== undefined && p.start_ms >= since ? 0 : undefined;
  };

  const processes = new Map<number, number>();
  let total = 0;
  for (const p of next.processes) {
    const from = base(p);
    if (p.cpu_ms === undefined || from === undefined) continue;
    const used = percent(p.cpu_ms - from);
    processes.set(p.pid, used);
    total += used;
  }
  if (processes.size === 0) return null;
  return { processes, total };
}

export function formatPercent(value: number | undefined): string {
  return value === undefined ? '—' : `${value.toFixed(1)}%`;
}
