import { useState } from 'react';
import type { Recording } from './lib/memory';
import { HandoffPage } from './components/HandoffPage';
import { MemoryPanel } from './components/MemoryPanel';

/** Tracks and records one process, on a page of its own (process.html?pid=…). */
export function ProcessPage() {
  const [recordings, setRecordings] = useState<Recording[]>([]);

  return (
    <HandoffPage page="process" title={(p) => `${p.name} (${p.pid})`}>
      {({ connection, process, reconnect }) => (
        <MemoryPanel
          session={connection.session}
          host={connection.host}
          process={process}
          recordings={recordings}
          onRecordingsChange={setRecordings}
          reconnect={reconnect}
        />
      )}
    </HandoffPage>
  );
}
