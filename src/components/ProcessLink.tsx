import { useEffect, useRef } from 'react';
import type { ProcessInfo } from '../types';
import { processHref, saveProcess, serveHandoffs } from '../lib/handoff';

/**
 * A process's name, linking to its page. Its hit area covers the whole table
 * row (.row-link), so the browser's own link menu, middle click and Ctrl-click
 * work anywhere on it. The page showing it has to call useProcessLinks.
 */
export function ProcessLink({ process }: { process: ProcessInfo }) {
  return (
    <a
      className="row-link"
      href={processHref(process.pid)}
      title={process.cmdline || `[${process.name}]`}
      draggable={false}
      onClick={() => saveProcess(process)}
    >
      {process.name}
    </a>
  );
}

/** Hands the session over to tabs opened from this page's ProcessLinks. */
export function useProcessLinks(processes: ProcessInfo[]) {
  const current = useRef(processes);
  useEffect(() => {
    current.current = processes;
  }, [processes]);
  useEffect(() => serveHandoffs((pid) => current.current.find((p) => p.pid === pid)), []);
}
