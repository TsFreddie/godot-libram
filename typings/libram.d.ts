// libram Worker API — available as a global in every libram JavaScript context.

interface LibramWorkerMessageEvent<T = any> {
  readonly data: T;
}

interface LibramWorkerErrorEvent {
  readonly message: string;
  readonly filename: string;
  readonly lineno: number;
  readonly colno: number;
  readonly error: any;
}

interface LibramWorker {
  onmessage: ((this: LibramWorker, event: LibramWorkerMessageEvent) => any) | null;
  onerror: ((this: LibramWorker, event: LibramWorkerErrorEvent) => any) | null;
  postMessage(message: any, transfer?: ArrayBuffer[]): void;
  addEventListener(type: "message", listener: (event: LibramWorkerMessageEvent) => any): void;
  addEventListener(type: "error", listener: (event: LibramWorkerErrorEvent) => any): void;
  removeEventListener(type: "message", listener: (event: LibramWorkerMessageEvent) => any): void;
  removeEventListener(type: "error", listener: (event: LibramWorkerErrorEvent) => any): void;
  terminate(): void;
}

declare const Worker: {
  new (path: string): LibramWorker;
};
