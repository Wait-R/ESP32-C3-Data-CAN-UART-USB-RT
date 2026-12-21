import type { Config, Status, Test, CanFrame, RadioStatus } from './types.ts'

export const op = {
  enter: 1,
  read: 2,
  apply: 3,
  leave: 4,
  pair: 5,
  unpair: 6,
  password: 7,
  clear: 8,
  reset: 9,
  led: 10,
  start: 11,
  stop: 12,
  ping: 13,
  test: 14,
  radioStatus: 15,
  history: 16,
  bytes: 32,
  can: 33,
  canResult: 34,
  canStats: 35,
}
const magic = Uint8Array.of(0xc3, 0x7a, 0x4c, 0x32, 0xa5, 0x5a, 0x81, 0x7e)
export const gate = Uint8Array.of(
  0x1b,
  0xf2,
  0x65,
  0x96,
  0xe7,
  0x04,
  0x21,
  0x3a,
  0xb8,
  0x09,
  0x17,
  0xc5,
  0x30,
  0xdf,
  0x77,
  0x94,
)
export const utf = new TextEncoder()
export function supportsManagement(fw: string) {
  const match = /^2\.(\d+)\.\d+$/.exec(fw)
  return !!match && +match[1] >= 2
}

// ENTER carries the gate and password. Subsequent management requests use
// the same gate so a rebooted device can consume them on a transparent path.
export function managementBody(
  kind: number, data: Uint8Array, local: Status | null, peer: Status | null,
) {
  if (kind === op.enter) return data
  if (kind < op.read || kind > op.history) throw Error('管理命令无效')
  const addressed = (kind === op.apply && data.length === 104) ||
    (kind === op.history && data[0] === 1) || kind === op.start
  if (!addressed) return concat(gate, data)
  if (!local || !peer || local.peer !== peer.mac || !/^(?:[0-9A-F]{2}:){5}[0-9A-F]{2}$/.test(peer.mac))
    throw Error('对端身份未确认，请重新读取两端状态')
  const identity = Uint8Array.of(local.binding, local.binding >>> 8,
    ...peer.mac.split(':').map(x => parseInt(x, 16)))
  return concat(gate, identity, data)
}
export function concat(...chunks: Uint8Array[]) {
  const out = new Uint8Array(chunks.reduce((n, c) => n + c.length, 0))
  let p = 0
  for (const c of chunks) {
    out.set(c, p)
    p += c.length
  }
  return out
}
export function crc(bytes: Uint8Array) {
  let n = 0xffffffff
  for (const b of bytes) {
    n ^= b
    for (let i = 0; i < 8; i++) n = (n >>> 1) ^ (n & 1 ? 0xedb88320 : 0)
  }
  return ~n >>> 0
}
function view(a: Uint8Array) {
  return new DataView(a.buffer, a.byteOffset, a.length)
}
export function encode(kind: number, id: number, data: Uint8Array = new Uint8Array()) {
  if (data.length > 1024) throw Error('帧过长')
  const out = new Uint8Array(18 + data.length),
    v = view(out)
  out.set(magic)
  out[8] = 2
  out[9] = kind
  v.setUint16(10, id, true)
  v.setUint16(12, data.length, true)
  out.set(data, 14)
  v.setUint32(out.length - 4, crc(out.subarray(8, -4)), true)
  return out
}
// UART1 configured for seven data bits carries configuration traffic as
// tagged pairs. Normal UART data and the on-board USB port never use this.
export function uart7(frame: Uint8Array) {
  const a = new Uint8Array(frame.length * 2)
  frame.forEach((v, i) => {
    a[i * 2] = 64 + (v >> 4)
    a[i * 2 + 1] = 80 + (v & 15)
  })
  return a
}
export class Uart7Decoder {
  high = -1
  feed(input: Uint8Array, ends?: number[]) {
    const out = []
    for (let i = 0; i < input.length; i++) {
      const n = input[i]
      if (n >> 4 === 4) {
        this.high = n & 15
        continue
      }
      if (n >> 4 === 5 && this.high >= 0) {
        out.push(this.high * 16 + (n & 15))
        ends?.push(i + 1)
      }
      this.high = -1
    }
    return Uint8Array.from(out)
  }
}
export class Decoder {
  pending: Uint8Array = new Uint8Array()
  reset() {
    this.pending = new Uint8Array()
  }
  feedCan(data: Uint8Array, handle: (frame: CanFrame, body: Uint8Array) => void) {
    this.feed(data, (_kind, _id, body) => {
      let frame: CanFrame
      try {
        frame = unpackCan(body)
      } catch {
        return
      }
      handle(frame, body)
    }, true)
  }
  // A LEAVE response can be followed by raw bytes in this same read. Stop exactly
  // at the accepted response and return the consumed count within this chunk.
  feed(data: Uint8Array, handle: (kind: number, id: number, body: Uint8Array) => unknown, canOnly = false) {
    const buf = concat(this.pending, data),
      v = view(buf)
    let i = 0
    while (i < buf.length) {
      i = buf.indexOf(magic[0], i)
      if (i < 0) {
        i = buf.length
        break
      }
      if (i + 14 > buf.length) break
      if (buf[i + 8] !== 2 || !magic.every((b, k) => buf[i + k] === b)) {
        i++
        continue
      }
      const n = v.getUint16(i + 12, true)
      // Ignore unrelated headers before waiting for a body on an unclassified byte stream.
      if (n > 1024 || (buf[i + 9] === op.can && (n < 6 || n > 14)) ||
          (buf[i + 9] === op.canResult && n !== 1) || (buf[i + 9] === op.canStats && n !== 64) ||
          (canOnly && (buf[i + 9] !== op.can || v.getUint16(i + 10, true) !== 0))) {
        i++
        continue
      }
      if (i + n + 18 > buf.length) break
      if (crc(buf.subarray(i + 8, i + 14 + n)) !== v.getUint32(i + 14 + n, true)) {
        i++
        continue
      }
      const action = handle(buf[i + 9], v.getUint16(i + 10, true), buf.slice(i + 14, i + 14 + n))
      i += 18 + n
      if (action === 'raw') {
        const used = i - this.pending.length
        this.reset()
        return used
      }
    }
    this.pending = buf.slice(i)
    return data.length
  }
}
export const rates = [20000, 50000, 100000, 125000, 250000, 500000, 800000, 1000000]
const parity = ['none', 'odd', 'even'] as const
const radio = ['auto', 'fast', 'balanced', 'long'] as const
export function hasRadioStatus(fw: string) {
  const v = /^2\.(\d+)\.(\d+)$/.exec(fw)
  return !!v && (+v[1] > 0 || +v[2] >= 6)
}
export function radioStatus(a: Uint8Array): RadioStatus[] {
  if (a.length !== 4 && a.length !== 8) throw Error('无线状态长度异常')
  const result: RadioStatus[] = []
  for (let i = 0; i < a.length; i += 4) {
    const [active, target, flags, saved] = a.subarray(i, i + 4)
    if (active > 3 || target > 3 || saved > 3) throw Error('无线档位异常')
    result.push({
      active: active ? radio[active] : null,
      target: target ? radio[target] : null,
      saved: radio[saved],
      powered: !!(flags & 1),
      retrying: !!(flags & 2),
      wiredFault: !!(flags & 4),
      fallback: !!(flags & 8),
      pending: !!(flags & 16),
      retained: !!(flags & 32),
      mismatch: !!(flags & 64),
    })
  }
  return result
}
export function pack(c: Config) {
  const name = utf.encode(c.name)
  const flags = [c.usbEnd, c.listen, c.reliable, c.enc]
  if (typeof c.name !== 'string' || !c.name.trim() || name.length > 24 || c.name.includes('\0'))
    throw Error('设备名需占用 1 至 24 字节')
  if (
    ![c.baud, c.can, c.mode, c.bits, c.stop, c.led, c.warn, c.protect, c.resume, c.resistor].every(
      Number.isInteger,
    ) ||
    !flags.every((x) => typeof x === 'boolean') ||
    !parity.includes(c.parity) ||
    !radio.includes(c.radio) ||
    !['raw', 'packet'].includes(c.usb) ||
    c.baud < 9600 ||
    c.baud > 921600 ||
    ![7, 8].includes(c.bits) ||
    ![1, 2].includes(c.stop) ||
    !rates.includes(c.can) ||
    c.led < 0 ||
    c.led > 100 ||
    c.mode < 1 ||
    c.mode > 7 ||
    c.resistor < 3300 ||
    c.resistor > 100000 ||
    !(1 <= c.resume && c.resume < c.warn && c.warn < c.protect && c.protect <= 120)
  )
    throw Error('参数越界，请检查接口参数、亮度、电阻与温度阈值')
  const a = new Uint8Array(52),
    v = view(a)
  a.set(name)
  a.set(
    [
      c.mode,
      +c.usbEnd,
      c.bits,
      c.stop,
      parity.indexOf(c.parity),
      +c.listen,
      +(c.usb === 'packet'),
      radio.indexOf(c.radio),
      +c.reliable,
      +c.enc,
      c.led,
      c.warn,
      c.protect,
      c.resume,
    ],
    24,
  )
  v.setUint32(40, c.baud, true)
  v.setUint32(44, c.can, true)
  v.setUint32(48, c.resistor, true)
  return a
}
export function unpack(a: Uint8Array): Config {
  const v = view(a)
  return {
    name: new TextDecoder().decode(a.slice(0, 24)).split('\0')[0],
    mode: a[24],
    usbEnd: !!a[25],
    bits: a[26],
    stop: a[27],
    parity: parity[a[28]],
    listen: !!a[29],
    usb: a[30] ? 'packet' : 'raw',
    radio: radio[a[31]],
    reliable: !!a[32],
    enc: !!a[33],
    led: a[34],
    warn: a[35],
    protect: a[36],
    resume: a[37],
    baud: v.getUint32(40, true),
    can: v.getUint32(44, true),
    resistor: v.getUint32(48, true),
  }
}
export const historyNames = [
  '',
  '无线断线',
  '连接恢复',
  '缓存溢出',
  '接口异常',
  '配置验证失败',
  '温度告警',
  '过温停机',
  '温度恢复',
  'NTC 开路',
  'NTC 短路',
  '配对成功',
  '解除绑定',
  '配置已更改',
  '链路同步清空',
  '配置会话超时',
  '无线重传',
  '存储异常',
  '配对超时',
  'CAN 未收到 ACK',
  'CAN 位错误',
  'CAN 帧格式或填充错误',
  'CAN 总线关闭',
  'CAN 仲裁失败',
  'CAN 启动失败',
  'CAN 发送失败',
  '设备启动',
  '恢复出厂',
  '清除普通统计',
  '软件重启',
  'CAN 其他错误',
  'CAN 总线恢复',
  'CAN 接收丢弃',
  'CAN 发送丢弃',
  'CAN 非法帧',
  'CAN 发送取消',
  'NTC 采样异常',
  '寿命记录回退',
]
export function snapshot(data: Uint8Array) {
  if (data.length < 140) throw Error('状态长度异常')
  const config = unpack(data),
    a = data.slice(52),
    v = view(a),
    f = a[12]
  const mac = (p: number) =>
    Array.from(a.subarray(p, p + 6), (b) => b.toString(16).padStart(2, '0'))
      .join(':')
      .toUpperCase()
  const t = (p: number) => (v.getInt16(p, true) === -32768 ? null : v.getInt16(p, true) / 10)
  const u = (p: number) => v.getUint32(p, true)
  const history: string[] = []
  for (let i = 48; i < 88; i += 5)
    if (a[i]) history.push('+' + u(i + 1) + ' s · ' + (historyNames[a[i]] || '其他异常'))
  const status: Status = {
    mac: mac(0),
    binding: view(data).getUint16(38, true),
    peer: a.slice(6, 12).some(Boolean) ? mac(6) : '',
    linked: !!(f & 1),
    pairing: !!(f & 2),
    alarm: !!(f & 4),
    hot: !!(f & 8),
    viaUSB: !!(f & 32),
    ...(f & 0x80 ? { radioRunning: !!(f & 0x40) } : {}),
    password: !!(f & 16),
    rssi: v.getInt8(13),
    temp: t(14),
    peak: t(16),
    uptime: u(20),
    fw: [a[18] >> 4, a[18] & 15, a[19]].join('.'),
    rx: u(24),
    tx: u(28),
    drops: u(32),
    retries: u(36),
    errors: u(40),
    disconnects: u(44),
    history,
  }
  return { config, status }
}
export function testStats(a: Uint8Array): Test {
  const v = view(a),
    u = (p: number) => v.getUint32(p, true)
  return {
    kind: a[0] === 1 ? 'range' : 'speed',
    rssi: v.getInt8(1),
    tx: u(4),
    rx: u(8),
    lost: u(12),
    retries: u(16),
    disconnects: u(20),
    rtt: u(24),
    maxRtt: u(28),
    elapsed: u(32),
    rate: u(36),
    reconnect: u(40),
  }
}
export function packCan(f: CanFrame) {
  if (
    !f || typeof f.ext !== 'boolean' || typeof f.rtr !== 'boolean' ||
    !Number.isInteger(f.id) ||
    f.id < 0 ||
    f.id > (f.ext ? 0x1fffffff : 2047) ||
    !Number.isInteger(f.dlc) ||
    f.dlc < 0 ||
    f.dlc > 8 ||
    !Array.isArray(f.data) || f.data.length !== (f.rtr ? 0 : f.dlc)
  )
    throw Error('CAN 帧参数无效')
  for (const b of f.data)
    if (!Number.isInteger(b) || b < 0 || b > 255) throw Error('CAN 帧参数无效')
  const a = new Uint8Array(6 + (f.rtr ? 0 : f.dlc))
  a[0] = +f.ext + 2 * +f.rtr
  a[1] = f.dlc
  view(a).setUint32(2, f.id, true)
  a.set(f.data, 6)
  return a
}
export function unpackCan(a: Uint8Array): CanFrame {
  if (a.length < 6 || a[0] > 3 || a[1] > 8 || a.length !== 6 + (a[0] & 2 ? 0 : a[1]))
    throw Error('CAN 数据长度无效')
  const f = {
    id: view(a).getUint32(2, true),
    dlc: a[1],
    ext: !!(a[0] & 1),
    rtr: !!(a[0] & 2),
    data: Array.from(a.slice(6)),
  }
  packCan(f)
  return f
}
