import { reactive, ref } from 'vue'
import { invoke, isTauri } from '@tauri-apps/api/core'
import { listen } from '@tauri-apps/api/event'
import { getCurrentWindow } from '@tauri-apps/api/window'
import {
  op,
  concat,
  gate,
  encode,
  Decoder,
  utf,
  pack,
  packCan,
  unpackCan,
  hasRadioStatus,
  supportsManagement,
  managementBody,
  radioStatus,
  snapshot,
  testStats,
  uart7,
  Uart7Decoder,
} from './codec'
import type { Port, Session, SerialOptions, Config, CanFrame, Test, Status } from './types'
import { simulate, releaseSim, simDestination } from './sim'
import { CanTracker, hasReceipts, newCanState } from './can'
import { decodeHistory, historyRequest, historyBlock, type HistoryKind } from './history'
export type { HistoryKind } from './history'
export * from './types'

const sims = ['SIM-A', 'SIM-B'].map((path) => ({ path, product: 'C3Link 模拟器' }))
export const ports = ref<Port[]>(sims)
export const sessions = reactive<Session[]>([])
type Handler = (s: Session, dir: 'rx' | 'tx', bytes: Uint8Array, frame?: CanFrame) => void
const handlers = new Set<Handler>()
export function subscribe(fn: Handler) {
  handlers.add(fn)
  return () => {
    handlers.delete(fn)
  }
}
function emit(s: Session, dir: 'rx' | 'tx', bytes: Uint8Array, frame?: CanFrame) {
  s[dir] += bytes.length
  for (const fn of handlers) fn(s, dir, bytes, frame)
}
function log(s: Session, text: string) {
  s.events.unshift({ time: Date.now(), text })
  if (s.events.length > 150) s.events.pop()
}
class DeviceRejection extends Error {
  constructor(readonly code: number, message: string) { super(message) }
}
type Pending = { id: number; k: number; done: (b: Uint8Array) => void; fail: (e: Error) => void }
class Channel {
  can = new CanTracker()
  decoder = new Decoder()
  id = 0
  pending?: Pending
  line = new Uart7Decoder()
  tail: Promise<unknown> = Promise.resolve()
  last = 0
  confirmed = 0
  resuming = false
  generation = 0
  port?: Port
  busy = 0
  closed = false
  seven = false
  serial<T>(fn: () => Promise<T>) {
    ++this.busy
    const generation = this.generation
    const p = this.tail.then(() => {
      if (this.closed || this.generation !== generation) throw Error('原串口会话已失效')
      return fn()
    }).finally(() => {
      --this.busy
    })
    this.tail = p.then(
      () => {},
      () => {},
    )
    return p
  }
}
const channels = new WeakMap<Session, Channel>()
function channel(s: Session) {
  const ch = channels.get(s)
  if (!ch || ch.closed) throw Error('端口已关闭')
  return ch
}
const canMode = (c: Config | null) => c?.mode === 6 || (c?.mode === 4 && c.usbEnd)
// Unknown ports remain usable as ordinary serial devices. Once identified, use
// the same physical endpoint rules as ingest() in device/main/core/io.c.
export function serialRouteBlock(s: Session) {
  const c = s.config
  if (!c) return ''
  const usb = !!s.status?.viaUSB
  if (canMode(c) && (s.sim || usb)) return '当前为 CAN 路径，请使用 CAN 助手'
  if ([2, 4, 6].includes(c.mode)) return '当前为 CAN 路径，此端口仅用于配置'
  if (!s.sim && ((c.mode === 1 && usb) || (c.mode === 3 && c.usbEnd !== usb)))
    return '此端口仅用于配置，请改用当前路径的业务端口'
  return ''
}
const packet = (s: Session) =>
  s.status?.viaUSB &&
  (canMode(s.config) ||
    (s.config?.usb === 'packet' &&
      ((s.config.mode === 3 && s.config.usbEnd) || s.config.mode === 5 || s.config.mode === 7)))

function clearRoute(s: Session) {
  s.requiresConfig = true
  s.config = s.peer = null
  s.status = s.remote = null
}

// A second tab may address the same board over UART, or its peer over USB.
// A read-only visit should not force both ends to re-enter configuration in turn.
function pauseRelated(s: Session, status: Status, config: Config, remote?: Status | null) {
  if (s.sim) return
  for (const other of sessions) {
    if (other === s || other.sim || other.pausedBy || other.state !== 'open' ||
        other.mode !== 'data' || !other.status || !other.config) continue
    const same = other.status.mac === status.mac
    const linked = other.status.mac === remote?.mac ||
      (config.mode <= 4 && other.config.mode <= 4 &&
        (status.peer === other.status.mac || other.status.peer === status.mac))
    if (!same && !linked) continue
    const ch = channel(other)
    if (ch.pending) continue
    other.pausedBy = s.path
    ++ch.generation // Cancel queued operations and the remaining chunks of a partial write.
    ch.can.stop(other.can)
    log(other, s.path + ' 正在管理关联设备，业务暂停')
  }
}
function revokeRelated(s: Session) {
  for (const other of sessions) {
    if (other.pausedBy !== s.path || other.requiresConfig) continue
    clearRoute(other)
    log(other, '关联设备配置可能已改变，请重新确认路径')
  }
}
function releaseRelated(s: Session) {
  for (const other of sessions) {
    if (other.pausedBy !== s.path) continue
    other.pausedBy = undefined
    if (!other.requiresConfig && other.state === 'open' && canMode(other.config))
      other.can.ready = hasReceipts(other)
  }
}

function receive(s: Session, data: Uint8Array) {
  const ch = channel(s)
  if (s.state === 'lost') return
  if ((ch.resuming || (s.mode === 'data' && !ch.pending)) && !packet(s)) return emit(s, 'rx', data)
  const raw = data
  // Save exact wire offsets across a fragmented seven-bit management frame.
  const ends: number[] | undefined = ch.seven && ch.pending?.k === op.leave ? [] : undefined
  if (ch.seven) data = ch.line.feed(data, ends)
  const used = ch.decoder.feed(data, (k, id, b) => {
    const p = ch.pending
    if (s.can.ready && (k === op.canResult || k === op.canStats)) {
      if (k === op.canResult) ch.can.receipt(s.can, id, b)
      else ch.can.stats(s.can, id, b)
      return
    }
    if (p && k === (p.k | 128) && p.id === id) {
      if (b[0] === 0) {
        ch.confirmed = Date.now()
        if (p.k === op.leave) ch.resuming = true
        p.done(b.slice(1))
        if (p.k === op.leave && !packet(s)) return 'raw'
      } else if (!b.length) p.fail(Error('设备应答为空'))
      else
        p.fail(
          new DeviceRejection(b[0],
            [
              '',
              '请求参数无效',
              '配置密码错误',
              '请重新进入配置',
              '对端未确认，请重新读取两端状态',
              p.k === op.history ? '读取历史存储失败' : '写入存储失败',
              '设备忙，请稍后再试',
              '本端保存失败，请重新读取两端状态',
              '对端保存失败，请重新读取两端状态',
              '两端配置不匹配，请核对路径、加密和固件版本',
              '绑定设备已改变，请重新进入配置并核对对端',
            ][b[0]] || '设备拒绝命令',
          ),
        )
    } else if ((s.mode === 'data' && !p) || (ch.resuming && id === 0)) {
      try {
        if (k === op.bytes) emit(s, 'rx', b)
        if (k === op.can) emit(s, 'rx', b, unpackCan(b))
      } catch {
        log(s, 'CAN 帧格式错误')
      }
    }
  })
  if (ch.resuming && !packet(s)) {
    const offset = ends ? ends[used - 1] : used
    if (offset < raw.length) emit(s, 'rx', raw.slice(offset))
  }
}
const write = (s: Session, b: Uint8Array) =>
  invoke<void>('serial_write', { path: s.path, data: Array.from(b) })
async function request(
  s: Session,
  k: number,
  data: Uint8Array = new Uint8Array(),
  password?: string,
): Promise<Uint8Array> {
  const ch = channel(s)
  if (s.state !== 'open') throw Error('设备未连接')
  if (k !== op.enter && s.mode === 'data') throw Error('请先进入配置模式')
  if (!s.sim && k !== op.enter && Date.now() - ch.confirmed > 55000) {
    invalidate(s)
    throw Error('配置会话已失去应答，已取消自动查询。请重新进入配置')
  }
  if (s.mode === 'test' && ![op.stop, op.test, op.leave, op.radioStatus].includes(k)) throw Error('请先停止无线测试')
  ch.last = Date.now()
  if (s.sim) {
    return simulate(s, k, data, password) ?? new Uint8Array()
  }
  const id = (ch.id = (ch.id % 65535) + 1)
  let frame = encode(k, id, managementBody(k, data, s.status, s.remote))
  if (ch.seven) frame = uart7(frame)
  let timer: ReturnType<typeof setTimeout> | undefined
  const generation = ch.generation
  try {
    const reply = await new Promise<Uint8Array>((done, fail) => {
      timer = setTimeout(
        () =>
          fail(
            Error(
              k === op.apply
                ? '保存应答超时，两端结果未知，请重新进入配置并核对'
                : '设备应答超时，已停止查询。请检查接口和参数并重新进入配置',
            ),
          ),
        2600,
      )
      ch.pending = { k, id, done, fail }
      void write(s, frame).catch(fail)
    })
    if (ch.generation !== generation) throw Error('原串口会话已失效')
    return reply
  } catch (e) {
    // A timed out command may already have committed, or the device may have
    // rebooted while a generic USB-UART adapter kept its COM handle open.
    if (generation === ch.generation &&
        (k === op.enter || !(e instanceof DeviceRejection) || e.code === 3 || e.code === 10)) {
      invalidate(s)
      log(s, '管理会话已失效，已停止自动查询，请重新进入配置')
    }
    throw e
  } finally {
    clearTimeout(timer)
    ch.pending = undefined
  }
}
async function readRadio(s: Session, local: Status, remote: Status | null) {
  if (!hasRadioStatus(local.fw)) return
  const ch = channel(s)
  const generation = ch.generation
  try {
    const [a, b] = radioStatus(await request(s, op.radioStatus))
    for (const [name, prev, now] of [['本端', s.status?.radio, a], ['对端', s.remote?.radio, b]] as const) {
      if (!now) continue
      if (prev?.retrying && !now.retrying && now.powered) log(s, name + '无线故障已恢复')
      if (prev?.wiredFault && !now.wiredFault) log(s, name + '有线接口故障已恢复')
    }
    local.radio = a
    if (remote) remote.radio = b
  } catch (e) {
    if (s.state !== 'open' || generation !== ch.generation) throw e
    delete local.radio
    if (remote) delete remote.radio
    log(s, '无线档位暂不可用 · ' + String(e))
  }
}
async function read(s: Session) {
  const ch = channel(s)
  const generation = ch.generation
  const b = await request(s, op.read)
  if (!s.sim) {
    if (b.length !== 140 && b.length !== 280) {
      invalidate(s)
      throw Error('状态长度异常，请重新进入配置')
    }
    const local = snapshot(b)
    const peer = b.length >= 280 ? snapshot(b.slice(140)) : null
    pauseRelated(s, local.status, local.config, peer?.status)
    if (!supportsManagement(local.status.fw) || (peer && !supportsManagement(peer.status.fw))) {
      invalidate(s)
      throw Error('管理协议不兼容，请等待 60 秒让设备退出配置，再将两端固件升级至 2.2.0 或更高的 2.x 版本')
    }
    if (peer && (local.status.peer !== peer.status.mac || peer.status.peer !== local.status.mac)) {
      invalidate(s)
      throw Error('两端绑定身份不一致，请重新确认配对')
    }
    await readRadio(s, local.status, peer?.status || null)
    if (ch.generation !== generation) throw Error('原串口会话已失效')
    s.config = local.config
    s.status = local.status
    s.peer = peer?.config || null
    s.remote = peer?.status || null
    s.requiresConfig = false
  }
}
export function enter(s: Session, password = '') {
  return channel(s).serial(async () => {
    if (s.pausedBy) throw Error(s.pausedBy + ' 正在管理关联设备')
    const p = utf.encode(password)
    if (p.length > 32) throw Error('密码最多 32 字节')
    const ch = channel(s)
    ch.decoder = new Decoder()
    ch.line = new Uart7Decoder()
    // Freeze before the first byte of ENTER, including any related endpoint
    // we already identified. Losing the reply must not re-enable TX.
    if (!s.sim) {
      s.requiresConfig = true
      if (s.status && s.config) pauseRelated(s, s.status, s.config, s.remote)
      ch.can.stop(s.can)
    }
    await request(s, op.enter, concat(gate, p), password)
    if (s.sim) ch.can.stop(s.can)
    else clearRoute(s)
    s.mode = 'config'
    log(s, '进入配置，业务暂停')
    await read(s)
  })
}
export function query(s: Session) {
  return channel(s).serial(() => read(s))
}
export function leave(s: Session) {
  return channel(s).serial(async () => {
    if (s.mode === 'data') return
    const generation = channel(s).generation
    try {
      await request(s, op.leave)
    } catch (e) {
      // Firmware may have entered transparent mode before its reply was lost.
      // Do not let a timer, queued request or close() put management bytes on the wire.
      if (channel(s).generation === generation) invalidate(s)
      log(s, '退出配置结果未知，已停止自动查询，请重新确认路径')
      throw e
    }
    await new Promise((r) => setTimeout(r, 160))
    if (channel(s).generation !== generation) throw Error('退出期间设备已断开')
    channel(s).resuming = false
    s.testNeedsApply = false
    s.mode = 'data'
    releaseRelated(s)
    if (s.requiresConfig) clearRoute(s)
    if (s.state === 'open' && !s.requiresConfig && canMode(s.config)) {
      s.can = newCanState()
      s.can.ready = hasReceipts(s)
    }
    log(s, '退出配置')
    if (
      !s.sim &&
      !s.requiresConfig &&
      !s.status?.viaUSB &&
      s.config &&
      (['baud', 'stop', 'parity', 'bits'] as const).some((k) => s.options[k] !== s.config![k])
    ) {
      const { baud, stop, parity, bits } = s.config
      const ch = channel(s)
      await invoke('serial_close', { path: s.path })
      s.options = { baud, stop, parity, bits }
      ch.seven = bits === 7
      s.state = 'connecting'
      try {
        await attach(s)
        localStorage.setItem('c3.serial.' + s.path, JSON.stringify(s.options))
        log(s, 'UART1 已按新参数重新打开')
      } catch (e) {
        invalidate(s)
        s.state = 'lost'
        throw Error('设备配置已保存，按新参数重开串口失败 ' + String(e))
      }
    }
  })
}
export function bindingKey(s: Session) {
  return s.status ? [s.status.mac, s.status.peer, s.status.binding].join('/') : ''
}

export function apply(s: Session, local: Config, peer?: Config) {
  // Capture the input versions before waiting behind polls or another writer.
  // A regular poll can replace the objects without changing the settings.
  const revision = () => JSON.stringify([bindingKey(s), s.config, peer && s.remote?.mac, peer && s.peer])
  const base = revision()
  return channel(s).serial(async () => {
    if (s.state !== 'open' || s.mode !== 'config') throw Error('请先进入配置模式')
    if (s.requiresConfig || !s.config || (peer && !s.peer) || revision() !== base)
      throw Error('设备配置已更改或尚未确认，请重新读取后再保存')
    if (peer && (s.status?.pairing || s.remote?.pairing)) throw Error('正在配对，请等待配对结束后重新读取')
    if (
      peer &&
      ((local.mode !== peer.mode && Math.min(local.mode, peer.mode) <= 4) ||
        ([3, 4].includes(local.mode) && local.usbEnd === peer.usbEnd) ||
        local.enc !== peer.enc)
    )
      throw Error('请检查两端路径、USB 方向和加密开关是否匹配')
    const changed = (c: Config, prev: Config | null) =>
      !prev || c.radio !== prev.radio || c.mode !== prev.mode || c.enc !== prev.enc
    const needsApply = changed(local, s.config) || !!(peer && changed(peer, s.peer))
    const data = peer ? concat(pack(local), pack(peer)) : pack(local)
    // An APPLY timeout can leave either side changed. Do not resume an old route
    // until an explicit snapshot has succeeded in this configuration session.
    if (needsApply) s.testNeedsApply = true
    if (!s.sim) {
      s.requiresConfig = true
      revokeRelated(s)
    }
    await request(s, op.apply, data)
    log(s, peer ? '本端、对端均已保存' : '本端已保存，未修改对端')
    try {
      await read(s)
    } catch {
      throw Error((peer ? '两端' : '本端') + '已保存，回读失败')
    }
  })
}
function update(s: Session, k: number, b?: Uint8Array, password?: string) {
  return channel(s).serial(async () => {
    if (k === op.pair || k === op.unpair) revokeRelated(s)
    await request(s, k, b, password)
    await read(s)
  })
}
export const pair = (s: Session) => update(s, op.pair)
export const unpair = (s: Session) => update(s, op.unpair)
export const clearStats = (s: Session) => update(s, op.clear)
export function setPassword(s: Session, password: string) {
  const b = utf.encode(password)
  if (b.length > 32) throw Error('密码最多 32 字节')
  return update(s, op.password, b, password)
}
export const reset = (s: Session, factory: boolean) =>
  channel(s).serial(async () => {
    if (s.mode !== 'config') throw Error('请先进入配置模式')
    try {
      await request(s, op.reset, Uint8Array.of(+factory))
    } finally {
      invalidate(s)
      if (s.sim) s.requiresConfig = false
    }
  })
export const ledTest = (s: Session, r: number, g: number, b: number) =>
  channel(s).serial(async () => {
    await request(s, op.led, Uint8Array.of(r, g, b))
  })
async function testRead(s: Session) {
  const data = await request(s, op.test)
  if (!s.sim) {
    if (s.status) await readRadio(s, s.status, s.remote)
    s.test = { ...testStats(data), localRadio: s.status?.radio, remoteRadio: s.remote?.radio }
  }
}
export function startTest(s: Session, kind: Test['kind']) {
  const identity = bindingKey(s)
  return channel(s).serial(async () => {
    if (identity !== bindingKey(s) || s.status?.pairing || s.remote?.pairing)
      throw Error('请重新读取两端绑定信息')
    if (s.testNeedsApply) throw Error('请先退出配置使参数生效，待两端恢复后重新进入测速')
    if (s.requiresConfig || s.status?.radio?.pending || s.remote?.radio?.pending)
      throw Error('配置变更待确认，请重新读取两端状态')
    await request(s, op.start, Uint8Array.of(kind === 'range' ? 1 : 2))
    s.mode = 'test'
    s.test = {
      kind,
      tx: 0,
      rx: 0,
      rssi: 0,
      retries: 0,
      lost: 0,
      disconnects: 0,
      rtt: 0,
      maxRtt: 0,
      elapsed: 0,
      rate: 0,
      reconnect: 0,
    }
    await testRead(s)
  })
}
export function stopTest(s: Session) {
  return channel(s).serial(async () => {
    await request(s, op.stop)
    s.mode = 'config'
    await read(s)
  })
}
export function history(s: Session, kind: HistoryKind, target = 0, before = 0) {
  const data = historyRequest(kind, target, before)
  const device = () => (target ? s.remote : s.status)?.mac
  const mac = device()
  const identity = bindingKey(s)
  return channel(s).serial(async () => {
    const reason = historyBlock(s, target)
    if (reason) throw Error(reason)
    if (!mac || mac !== device() || identity !== bindingKey(s)) throw Error('历史记录来源已变化，请重新读取')
    const reply = await request(s, op.history, data)
    return { target, mac, ...decodeHistory(reply, kind, before) }
  })
}
export function queryCan(s: Session) {
  const ch = channel(s)
  return ch.serial(async () => {
    if (s.sim || s.state !== 'open' || s.mode !== 'data' || s.pausedBy || s.requiresConfig || !s.can.ready || ch.can.query) return
    const seq = ch.can.next()
    ch.can.query = { seq, at: Date.now() }
    try {
      await write(s, encode(op.canStats, seq))
    } catch (err) {
      ch.can.query = undefined
      s.can.stale = true
      throw err
    }
  })
}
function transfer(s: Session, bytes: Uint8Array, f?: CanFrame) {
  return channel(s).serial(async () => {
    if (s.mode !== 'data' || s.state !== 'open') throw Error('当前无法发送业务数据')
    if (s.pausedBy) throw Error(s.pausedBy + ' 正在管理关联设备，业务暂停')
    if (s.requiresConfig) throw Error('请进出配置重新确认路径')
    const blocked = !f && serialRouteBlock(s)
    if (blocked) throw Error(blocked)
    if (
      f &&
      ((!s.sim && !s.status?.viaUSB) ||
        !canMode(s.config) ||
        (s.config?.mode === 6 ? s.config.listen : s.peer?.mode !== 4 || s.peer.usbEnd || s.peer.listen))
    )
      throw Error('请从已配置的 USB 转 CAN 端口发送，并检查只监听开关')
    const ch = channel(s)
    const generation = ch.generation
    const tracker = ch.can
    const writeChunk = async (data: Uint8Array) => {
      await write(s, data)
      // A previous session must never submit its remaining fragments after a reconnect.
      if (ch.closed || generation !== ch.generation) throw Error('发送期间设备已断开')
    }
    let ticket = 0
    if (s.sim) {
      const dest = simDestination(s, sessions, bytes.length)
      if (f) {
        ticket = tracker.track(s.can, f)
        tracker.finish(s.can, ticket, 'ok', '模拟成功')
      }
      emit(s, 'tx', bytes, f)
      emit(dest, 'rx', bytes, f)
    } else {
      if (f) {
        if (s.can.ready) ticket = tracker.track(s.can, f)
        try {
          await writeChunk(encode(op.can, ticket, bytes))
        } catch (err) {
          tracker.finish(s.can, ticket, 'unknown', '写入异常 · 未确认')
          throw err
        }
      } else if (packet(s)) {
        for (let i = 0; i < bytes.length; i += 900)
          await writeChunk(encode(op.bytes, 0, bytes.slice(i, i + 900)))
      } else await writeChunk(bytes)
      emit(s, 'tx', bytes, f)
    }
    if (f) s.can.written++
    return ticket
  })
}
export const send = async (s: Session, data: Uint8Array) => { await transfer(s, data) }
export const sendCan = (s: Session, f: CanFrame) => {
  const bytes = packCan(f)
  return transfer(s, bytes, unpackCan(bytes))
}

function invalidate(s: Session) {
  const ch = channel(s)
  revokeRelated(s)
  releaseRelated(s)
  s.pausedBy = undefined
  ch.generation++
  ch.can.stop(s.can)
  ch.resuming = false
  ch.confirmed = 0
  ch.decoder.reset()
  ch.line = new Uart7Decoder()
  s.requiresConfig ||= !!s.status || s.mode !== 'data' || ch.pending?.k === op.enter
  s.config = s.peer = null
  s.status = s.remote = null
  s.test = null
  s.testNeedsApply = false
  s.mode = 'data'
}

async function attach(s: Session) {
  const ch = channel(s)
  const generation = ch.generation
  if (!s.sim) await invoke('serial_open', { path: s.path, ...s.options })
  if (ch.closed || generation !== ch.generation) {
    if (!s.sim) await invoke('serial_close', { path: s.path })
    if (!ch.closed) throw Error('端口打开期间设备已断开')
    return
  }
  ch.decoder = new Decoder()
  ch.line = new Uart7Decoder()
  ch.resuming = false
  s.state = 'open'
  log(s, '端口已打开')
}
export async function open(path: string, options: Partial<SerialOptions> = {}): Promise<Session> {
  if (!path || sessions.some((s) => s.path === path)) throw Error('端口无效或已打开')
  const sim = sims.some((p) => p.path === path)
  const opts: SerialOptions = { baud: 115200, bits: 8, stop: 1, parity: 'none', ...options }
  const s: Session = reactive({
    can: newCanState(),
    path,
    label: path,
    state: 'connecting',
    mode: 'data',
    sim,
    requiresConfig: false,
    testNeedsApply: false,
    options: opts,
    config: null,
    peer: null,
    status: null,
    remote: null,
    tx: 0,
    rx: 0,
    events: [],
    test: null,
  } as Session)
  const ch = new Channel()
  ch.port = ports.value.find((p) => p.path === path)
  ch.seven = opts.bits === 7 && ch.port?.vid !== 0x303a
  channels.set(s, ch)
  sessions.push(s)
  try {
    await attach(s)
    return s
  } catch (e) {
    if (sessions.includes(s)) sessions.splice(sessions.indexOf(s), 1)
    throw e
  }
}
export async function close(s: Session) {
  const ch = channel(s)
  if (s.state === 'open') {
    if (s.mode !== 'data' || ch.busy) await leave(s).catch(() => {})
    if (s.sim) releaseSim(s)
    else await invoke('serial_close', { path: s.path }).catch(() => {})
  }
  ch.can.stop(s.can)
  ch.closed = true
  if (sessions.includes(s)) sessions.splice(sessions.indexOf(s), 1)
}
let scanning = false
export async function refresh() {
  if (scanning || !isTauri()) return
  scanning = true
  try {
    const list = await invoke<Port[]>('serial_list')
    ports.value = [...list, ...sims]
    for (const s of sessions) {
      if (s.state !== 'lost' || s.sim) continue
      const p = channel(s).port
      if (
        !p?.serial ||
        list.filter((d) => d.serial === p.serial && p.vid === d.vid && p.pid === d.pid).length !== 1 ||
        !list.some(
          (d) => d.path === s.path && d.serial === p.serial && p.vid === d.vid && p.pid === d.pid,
        )
      )
        continue
      s.state = 'connecting'
      try {
        await attach(s)
      } catch {
        s.state = 'lost'
      }
    }
  } finally {
    scanning = false
  }
}
let initialized = false
export async function init() {
  if (initialized) return
  initialized = true
  if (isTauri()) {
    await listen<{ path: string; data: number[] }>('serial-rx', ({ payload: p }) => {
      const s = sessions.find((s) => s.path === p.path)
      if (s) receive(s, Uint8Array.from(p.data))
    })
    await listen<{ path: string; error: string }>('serial-lost', ({ payload: p }) => {
      const s = sessions.find((s) => s.path === p.path)
      if (s) {
        channel(s).pending?.fail(Error(p.error))
        invalidate(s)
        s.state = 'lost'
        log(s, p.error)
      }
    })
    const win = getCurrentWindow()
    await win.onCloseRequested(async (e) => {
      e.preventDefault()
      await Promise.allSettled(sessions.slice().map(close))
      await win.destroy()
    })
    window.setInterval(() => void refresh().catch(() => {}), 1800)
  }
  await import('./script').then((m) => m.install())
  window.setInterval(() => {
    for (const s of sessions) {
      channel(s).can.expire(s.can)
      if (s.state !== 'open' || s.mode === 'data') continue
      const ch = channel(s)
      if (!ch.busy && Date.now() - ch.last > (s.mode === 'test' ? 450 : 2900))
        void ch.serial(() => (s.mode === 'test' ? testRead(s) : read(s))).catch((e) => log(s, String(e)))
    }
  }, 250)
  await refresh()
}
