export function start() {
  const w = new Worker("./libram_worker_child.js");
  w.onmessage = (e) => {
    globalThis.__relative_result = String(e.data);
    w.terminate();
  };
  w.postMessage({ value: 8 });
}
