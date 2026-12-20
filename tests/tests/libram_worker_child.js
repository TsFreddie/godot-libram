self.onmessage = (event) => {
  const value = Number(event.data.value);
  self.postMessage(String(value * 2));
};
