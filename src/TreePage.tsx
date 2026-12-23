import { HandoffPage } from './components/HandoffPage';
import { TreePanel } from './components/TreePanel';

/** CPU use and memory of a process and all its descendants, GPU included (tree.html?pid=…). */
export function TreePage() {
  return (
    <HandoffPage page="tree" title={(p) => `${p.name} (${p.pid}) tree`}>
      {({ connection, process, reconnect }) => (
        <TreePanel session={connection.session} process={process} reconnect={reconnect} />
      )}
    </HandoffPage>
  );
}
