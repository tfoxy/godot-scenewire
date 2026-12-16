// Simulate background scheduling in the headless client check page.
export interface Applied {
  connection: number;
  seq: number;
  at: number;
}
export interface LifecycleShot {
  connection: number;
  seq: number;
  frame: number;
}
export interface LifecycleProbe {
  applied: Applied[];
  connections: number;
  start: number | null;
  end: number | null;
  shot?: LifecycleShot & { png: string };
  onSubmitted?: (seq: number, connection: number) => void;
  suspend(ms: number, loseSocket: boolean): Promise<void>;
}

export function simulateLifecycle(noReconnect: boolean): LifecycleProbe {
  const raf = window.requestAnimationFrame.bind(window);
  const cancel = window.cancelAnimationFrame.bind(window);
  let suspended = false;
  let frozen = false;
  let id = 0;
  let socket: WebSocket | undefined;
  const queued = new Map<number, FrameRequestCallback>();
  const scheduled = new Map<number, number>();
  const deferred: (() => void)[] = [];
  const probe: LifecycleProbe = {
    applied: [],
    connections: 0,
    start: null,
    end: null,
    async suspend(ms, loseSocket) {
      suspended = true;
      frozen = loseSocket;
      this.start = Date.now();
      if (loseSocket) socket?.close(4000, "simulated socket loss");
      await new Promise((resolve) => setTimeout(resolve, ms));
      this.end = Date.now();
      frozen = false;
      for (const notify of deferred.splice(0)) notify();
      suspended = false;
      for (const [id, callback] of queued) schedule(id, callback);
      queued.clear();
    },
  };
  function schedule(id: number, callback: FrameRequestCallback) {
    scheduled.set(
      id,
      raf((t) => {
        scheduled.delete(id);
        if (suspended) queued.set(id, callback);
        else callback(t);
      }),
    );
  }
  window.requestAnimationFrame = (callback) => {
    const key = ++id;
    if (suspended) queued.set(key, callback);
    else schedule(key, callback);
    return key;
  };
  window.cancelAnimationFrame = (key) => {
    const nativeId = scheduled.get(key);
    if (nativeId !== undefined) cancel(nativeId);
    scheduled.delete(key);
    queued.delete(key);
  };

  const NativeSocket = window.WebSocket;
  window.WebSocket = class extends NativeSocket {
    private connection = ++probe.connections;

    constructor(url: string | URL, protocols?: string | string[]) {
      if (noReconnect && probe.connections > 0)
        throw new Error("sabotage: reconnect refused");
      super(url, protocols);
      socket = this;
      for (const name of ["onmessage", "onclose"] as const) {
        const native = Object.getOwnPropertyDescriptor(
          NativeSocket.prototype,
          name,
        );
        if (!native?.set) throw new Error(`missing ${name} setter`);
        let handler: ((ev: MessageEvent | CloseEvent) => void) | null = null;
        Object.defineProperty(this, name, {
          get: () => handler,
          set: (next: typeof handler) => {
            handler = next;
            native.set?.call(
              this,
              next &&
                ((ev: MessageEvent | CloseEvent) => {
                  if (frozen) deferred.push(() => next.call(this, ev));
                  else next.call(this, ev);
                }),
            );
          },
        });
      }
    }

    override send(data: Parameters<WebSocket["send"]>[0]) {
      if (typeof data === "string") {
        const ack = JSON.parse(data);
        if (ack.type === "ack" && ack.stage === "applied")
          probe.applied.push({
            connection: this.connection,
            seq: ack.seq,
            at: Date.now(),
          });
        if (ack.type === "ack" && ack.stage === "submitted")
          probe.onSubmitted?.(ack.seq, this.connection);
      }
      super.send(data);
    }
  };
  return probe;
}
