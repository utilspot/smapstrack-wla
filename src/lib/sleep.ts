export function sleep(ms: number, signal: { cancelled: boolean }) {
  return new Promise<void>((resolve) => {
    const id = window.setTimeout(resolve, ms);
    if (signal.cancelled) {
      window.clearTimeout(id);
      resolve();
    }
  });
}
