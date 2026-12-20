import { defaultConfig, type Session, type Status, type Config } from './types'
import { op, unpack } from './codec'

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
    fw: '2.0.0',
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
    case op.read:
      read()
      break
    case op.apply:
      if (b.length > 52 && !online()) throw Error('对端未连接')
      a.config = unpack(b)
      if (b.length > 52) p.config = unpack(b.slice(52))
      record('配置已更改')
      break
    case op.pair:
      paired = true
      record('配对成功')
      break
    case op.unpair:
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
