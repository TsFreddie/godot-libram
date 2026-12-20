self.onmessage = (event) => {
  const view = new Int32Array(event.data.buf);
  Atomics.store(view, 0, 12345);
  self.postMessage("stored");
};
