import { defaultConfig, validateChange, type Session, type Status, type Config } from './types'
import { crc, op, unpack } from './codec'

const start = Date.now()
function node(label: string, usbEnd: boolean) {
  const config = { ...defaultConfig(), name: 'C3Link ' + label, usbEnd }
  const status: Status = {
    mac: '02:43:33:00:00:0' + (usbEnd ? 1 : 2),
    peer: '',
    linked: false,
    pairing: false,
    rssi: -49,
    temp: 31.4,
    peak: 33.2,
    hot: false,
    alarm: false,
    password: false,
    uptime: 0,
    fw: '2.2.1',
    binding: 1,
    rx: 0,
    tx: 0,
    drops: 0,
    retries: 0,
    errors: 0,
    disconnects: 0,
    history: [],
  }
  return { config, status, pass: '', since: 0 }
}
const pair = [node('A', true), node('B', false)]
let paired = true
let owner = ''
const powered = (c: Config) => c.mode !== 5 && c.mode !== 6
const online = () => paired && pair.every(d => powered(d.config))
const index = (s: Session) => (s.path === 'SIM-A' ? 0 : 1)
export function releaseSim(s: Session) {
  if (owner === s.path) owner = ''
}
export function simDestination(s: Session, sessions: Session[], count: number) {
  if (owner) throw Error('模拟设备正在配置，两端业务暂停')
  const a = pair[index(s)]
  const local = a.config.mode >= 5
  if (!local && !online()) throw Error('模拟设备未连接')
  const b = pair[1 - index(s)].config
  if (!local && (a.config.mode !== b.mode || (b.mode >= 3 && b.usbEnd === a.config.usbEnd)))
    throw Error('两端路径不匹配')
  const to = (!local && sessions.find((d) => d.sim && s !== d && d.state === 'open')) || s
  a.status.rx += count
  pair[index(to)].status.tx += count
  return to
}
export function simulate(s: Session, k: number, b: Uint8Array, password?: string) {
  const a = pair[index(s)],
    p = pair[1 - index(s)]
  const now = Date.now()
  function read() {
    for (const d of pair) {
      d.status.uptime = Math.floor((now - start) / 1000)
      d.status.temp = Math.round(312 + 6 * Math.sin(now / 5000)) / 10
      d.status.radioRunning = powered(d.config)
      d.status.linked = online()
      d.status.password = !!d.pass
      d.status.rssi = online() ? -50 + Math.round(3 * Math.sin(now / 1600)) : 0
      d.status.peer = paired ? (d === a ? p : a).status.mac : ''
    }
    s.config = { ...a.config }
    s.peer = online() ? { ...p.config } : null
    s.status = structuredClone(a.status)
    s.remote = online() ? structuredClone(p.status) : null
  }
  function record(text: string) {
    a.status.history.unshift('+' + Math.floor((now - start) / 1000) + ' s · ' + text)
    a.status.history.length = Math.min(8, a.status.history.length)
  }
  if (k === op.enter) {
    if (owner && owner !== s.path) throw Error('另一端正在管理模拟设备')
    if (a.pass !== password) {
      record('配置验证失败')
      throw Error('配置密码错误')
    }
    owner = s.path
    return
  }
  if (owner !== s.path) throw Error('模拟配置会话已结束')
  switch (k) {
    case op.leave:
      read()
      owner = ''
      break
    case op.history:
      if (b[0] && !online()) throw Error('对端未连接')
      return demoHistory(b, b[0] ? 1 - index(s) : index(s))
    case op.read:
      read()
      break
    case op.apply: {
      if (b.length !== 52 && b.length !== 104) throw Error('配置长度异常')
      const local = unpack(b)
      const remote = b.length === 104 ? unpack(b.slice(52)) : undefined
      validateChange(a.config, paired, local, remote)
      if (remote && !online()) throw Error('对端未连接')
      a.config = local
      if (remote) p.config = remote
      record('配置已更改')
      break
    }
    case op.pair:
      for (const d of pair) d.status.binding = (d.status.binding + 1) & 65535
      paired = true
      record('配对成功')
      break
    case op.unpair:
      for (const d of pair) d.status.binding = (d.status.binding + 1) & 65535
      paired = false
      record('解除绑定')
      break
    case op.password:
      a.pass = password || ''
      break
    case op.clear:
      Object.assign(a.status, {
        rx: 0,
        tx: 0,
        drops: 0,
        retries: 0,
        errors: 0,
        disconnects: 0,
        history: [],
        peak: a.status.temp,
      })
      break
    case op.reset:
      if (b[0]) {
        paired = false
        pair[index(s)] = node(index(s) ? 'B' : 'A', !index(s))
      }
      owner = ''
      break
    case op.start:
      if (!online()) throw Error('无线已关闭或对端未连接')
      a.since = now
      break
    case op.test: {
      const kind = s.test?.kind || 'range',
        speed = kind === 'speed'
      const elapsed = now - a.since,
        tx = Math.floor(elapsed / (speed ? 8 : 100))
      s.test = {
        kind,
        tx,
        rx: tx,
        lost: 0,
        retries: Math.floor(tx / 110),
        disconnects: 0,
        rssi: -50 + Math.round(Math.sin(now / 1000) * 4),
        rtt: 4,
        maxRtt: 9,
        elapsed,
        rate: speed ? 112500 : 320,
        reconnect: 0,
      }
      break
    }
  }
}

// Fixed example history from earlier boots. Exercise the same wire decoder as hardware.
function demoHistory(request: Uint8Array, device: number) {
  const kind = request[1]
  const before = new DataView(request.buffer, request.byteOffset).getUint32(2, true)
  const newest = kind === 4 ? 1 : kind === 2 ? 96 : 14
  const top = Math.min(newest, before ? before - 1 : newest)
  const size = kind === 4 ? 160 : 32
  const count = Math.min(top, 8)
  const bytes = new Uint8Array(8 + size * count)
  bytes.set([1, kind, count, 1])
  if (top > count) new DataView(bytes.buffer).setUint32(4, top - count + 1, true)
  for (let i = 0; i < count; ++i) {
    const seq = top - i
    const v = new DataView(bytes.buffer, 8 + size * i, size)
    const boot = 11 + device
    if (kind === 4) {
      v.setUint32(4, boot, true)
      v.setInt16(8, 621 + device * 62, true)
      const stats = [70812 + device * 1600, 52701582, 8123456, 13, 954, 21, 28, 0,
        43754, 35677, 6, 1, 62254, 64200, 3, 4, 1]
      stats.forEach((n, j) => v.setBigUint64(16 + j * 8, BigInt(n), true))
      continue
    }
    v.setUint32(0, seq, true)
    v.setUint32(4, boot - 1 - Number(kind === 2 && seq <= 84), true)
    v.setUint32(8, (kind === 2 && seq > 84 ? seq - 84 : seq) * 300, true)
    if (kind === 2) {
      const t = Math.round(360 + 65 * Math.sin(seq / 3) + device * 51)
      const r = Math.round(-52 - 15 * Math.sin(seq / 2) - device * 3)
      const silent = seq % 13 === 0
      const weak = r < -64
      ;[t, t - 13, t + 17].forEach((x, j) => v.setInt16(12 + 2 * j, seq === 88 ? -32768 : x, true))
      ;[r, r - 6, r + 4].forEach((x, j) => v.setInt8(18 + j, silent ? 0 : x))
      v.setUint8(21, silent ? 255 : weak ? 93 : 100)
      v.setUint16(22, silent ? 0 : weak ? 13 : 1, true)
      v.setUint16(24, weak && !silent ? 1 : 0, true)
      v.setUint16(26, 300, true)
    } else {
      const codes = kind === 1 ? [26, 13, 1, 2, 3, 16, 13] : [19, 25, 20, 21, 22, 31, 23]
      const code = codes[(seq - 1) % codes.length]
      bytes.set([code, kind === 1 ? 1 : 2, code === 1 ? 2 : 3, 2], v.byteOffset + 12)
      v.setInt16(16, 321 + seq + device * 51, true)
      v.setInt8(18, code === 1 ? 0 : -47 - seq)
      v.setUint32(20, code === 19 ? 5 : 1, true)
      v.setUint32(24, 500000, true)
    }
    v.setUint32(28, crc(bytes.subarray(v.byteOffset, v.byteOffset + 28)), true)
  }
  return bytes
}
