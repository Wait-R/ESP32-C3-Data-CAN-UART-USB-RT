import { invoke, isTauri } from '@tauri-apps/api/core'
import { listen } from '@tauri-apps/api/event'
import * as hub from './index'
import { utf } from './codec'

// Browser callers share a JS realm with Vue. Return plain detached objects even
// for nested properties and event callbacks, just like the IPC script clients.
function copy<T>(value: T): T {
  if (Array.isArray(value)) return value.map(copy) as T
  if (value && typeof value === 'object')
    return Object.fromEntries(Object.entries(value).map(([key, child]) => [key, copy(child)])) as T
  return value
}

type Call = { method: string; args?: unknown[]; target?: string; id: string }
export async function install() {
  let selected = ''
  const traffic = new WeakMap<
    hub.Session,
    { time: number; dir: string; bytes: number[]; length: number; truncated: boolean; frame?: hub.CanFrame }[]
  >()
  hub.subscribe((s, dir, b, frame) => {
    const a = traffic.get(s) || []
    if (!traffic.has(s)) traffic.set(s, a)
    a.push({ time: Date.now(), dir, bytes: Array.from(b.subarray(0, 1024)), length: b.length, truncated: b.length > 1024, frame })
    if (a.length > 100) a.shift()
  })
  function target(path?: string) {
    const s =
      hub.sessions.find((s) => s.path === (path || selected)) ||
      (!path && !selected && hub.sessions.length === 1 ? hub.sessions[0] : null)
    if (!s) throw Error('请指定已连接的目标端口 target')
    return s
  }
  function api(path?: string) {
    const get = () => target(path)
    const state = () => {
      const s = get()
      return copy({
        path: s.path,
        state: s.state,
        mode: s.mode,
        config: s.config,
        status: s.status,
        remote: s.remote,
        peer: s.peer,
        rx: s.rx,
        tx: s.tx,
        test: s.test,
        requiresConfig: s.requiresConfig,
        pausedBy: s.pausedBy,
        testNeedsApply: s.testNeedsApply,
      })
    }
    const enter = async (p = '') => {
      await hub.enter(get(), p)
      return state()
    }
    const methods = {
      ping: () => ({ version: 2 }),
      methods: (): string[] => Object.keys(methods),
      ports: () => copy(hub.ports.value),
      devices: () => hub.sessions.map((s) => s.path),
      connect: async (port: string, opts?: hub.SerialOptions) => {
        const s = await hub.open(port, opts)
        selected = ''
        return s.path
      },
      disconnect: async () => {
        const s = get()
        await hub.close(s)
        traffic.delete(s)
        if (s.path === selected) selected = ''
      },
      tgt: (port?: string) => (selected = target(port).path),
      enter,
      gate: enter,
      exit: () => hub.leave(get()),
      query: async () => {
        await hub.query(get())
        return state()
      },
      status: () => copy(get().status),
      state,
      peer: () => copy(get().remote),
      events: () => copy(get().events),
      warnings: () => copy(get().status?.history),
      history: (kind: hub.HistoryKind, target = 0, before = 0) => hub.history(get(), kind, target, before),
      log: () => copy(traffic.get(get()) || []),
      chart: () => (traffic.get(get()) || []).map((e) => [e.time, e.length, e.dir]),
      pair: () => hub.pair(get()),
      unpair: () => hub.unpair(get()),
      send: (data: string | number[]) => {
        if (typeof data === 'string' && data.length) return hub.send(get(), utf.encode(data))
        if (!Array.isArray(data) || !data.length) throw Error('请输入非空字符串或字节数组')
        for (const v of data)
          if (!Number.isInteger(v) || v < 0 || v > 255) throw Error('每个字节必须是 0 到 255 的整数')
        return hub.send(get(), Uint8Array.from(data))
      },
      sendCan: (frame: hub.CanFrame) => hub.sendCan(get(), frame),
      canStatus: () => copy(get().can),
      queryCan: () => hub.queryCan(get()),
      setParams: (local: Partial<hub.Config>, peer?: Partial<hub.Config>) => {
        const s = get()
        if (!s.config || (peer && !s.peer)) throw Error('请先读取目标配置')
        return hub.apply(s, { ...s.config, ...local }, peer ? { ...s.peer!, ...peer } : undefined)
      },
      startTest: (kind: 'speed' | 'range') => hub.startTest(get(), kind),
      stopTest: () => hub.stopTest(get()),
      route: (name: string) => window.dispatchEvent(new CustomEvent('c3-route', { detail: name })),
      theme: (name: string) => window.dispatchEvent(new CustomEvent('c3-theme', { detail: name })),
    }
    return methods
  }
  function call(method: string, args: unknown[] = [], path?: string) {
    const methods = api(path)
    if (!Object.hasOwn(methods, method)) throw Error('未知方法 ' + method)
    return Reflect.apply(methods[method as keyof typeof methods], null, args)
  }
  Object.assign(window, {
    C3: {
      ...api(),
      cmd: call,
      cmdName: call,
      on: (fn: Parameters<typeof hub.subscribe>[0]) =>
        hub.subscribe((s, dir, data, frame) => fn(copy(s), dir, data.slice(), copy(frame))),
      bridgeStart: () => invoke('bridge_start'),
      bridgeStop: () => invoke('bridge_stop'),
    },
  })
  if (isTauri())
    await listen<Call>('c3-call', async ({ payload: p }) => {
      let result
      try {
        result = { ok: true, data: (await call(p.method, p.args, p.target)) ?? null }
      } catch (e) {
        result = { ok: false, error: String(e) }
      }
      await invoke('c3_result', { id: p.id, result })
    })
}
