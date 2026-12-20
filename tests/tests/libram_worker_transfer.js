self.onmessage = (event) => {
  const view = new Int32Array(event.data.buffer);
  const before = view[0];
  view[0] = 777;
  self.postMessage(String(before));
};
