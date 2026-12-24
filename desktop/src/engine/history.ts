import { crc, historyNames } from './codec.ts'
import type { Session } from './types.ts'

export type HistoryKind = 1 | 2 | 3 | 4
export const lifeFields = [
  'seconds', 'rxBytes', 'txBytes', 'drops', 'retries', 'errors', 'disconnects', 'protections',
  'canRx', 'canTx', 'canFailed', 'busOff', 'onlineSeconds', 'expectedSeconds',
  'canRxLost', 'canTxLost', 'ntcFaults',
] as const
export type Lifetime = {
  kind: 4, boots: number, peak: number | null, lostRecords: number
} & Record<typeof lifeFields[number], string>
type Stamp = { seq: number, boot: number, seconds: number }
export type HistoryEvent = Stamp & {
  kind: 1 | 3, code: number, label: string, mode: number, flags: number, rate: number,
  temp: number | null, rssi: number | null, count: number, can: number
}
export type Trend = Stamp & {
  kind: 2, temp: number | null, low: number | null, high: number | null,
  rssi: number | null, weakest: number | null, strongest: number | null,
  online: number | null, retries: number, disconnects: number, span: number
}
export type HistoryRow = HistoryEvent | Trend | Lifetime

// Hold at most four kinds per side for one binding in an open port session.
// A dropped radio peer can disappear from READ without changing this identity.
export type HistorySnapshot = {
  mac: string, fw: string, updated: number, next: number, flags: number, rows: HistoryRow[]
}
const histories = new WeakMap<Session, { identity: string, views: Map<string, HistorySnapshot> }>()
export function historyViews(s: Session, identity: string) {
  let cache = histories.get(s)
  if (!cache || (identity && identity !== cache.identity)) {
    cache = { identity, views: new Map() }
    histories.set(s, cache)
  }
  return cache.views
}

export function hasHistory(fw?: string) {
  const v = fw?.match(/^2\.(\d+)\.(\d+)$/)
  return !!v && +v[1] >= 1
}

export function historyBlock(s: Session, target: number) {
  if (s.mode !== 'config' || s.state !== 'open') return '进入配置后可读取历史诊断'
  if (s.requiresConfig || !s.status) return '请先重新读取设备状态'
  if (target && (!s.remote || !s.status.linked || s.status.peer !== s.remote.mac ||
      s.status.pairing || s.remote.pairing || s.status.radio?.pending || s.remote.radio?.pending))
    return '两端稳定配对并同步后可读取对端记录'
  if (!hasHistory(s.status.fw) || (target && !hasHistory(s.remote?.fw)))
    return '历史诊断请使用配套的 2.2.1 固件，读取对端需两台均升级'
  return ''
}

export function historyRequest(kind: HistoryKind, target: number, before: number) {
  if (![1, 2, 3, 4].includes(kind) || ![0, 1].includes(target) || !Number.isInteger(before) ||
      before < 0 || before > 0xffffffff || (kind === 4 && before !== 0))
    throw Error('历史查询参数无效')
  const bytes = new Uint8Array(6)
  bytes.set([target, kind])
  new DataView(bytes.buffer).setUint32(2, before, true)
  return bytes
}

export function decodeHistory(bytes: Uint8Array, kind: HistoryKind, before = 0) {
  const [version, type, count, flags] = bytes
  const size = kind === 4 ? 160 : 32
  if (version !== 1 || type !== kind || flags & ~3 || (kind === 4 ? count !== 1 || before : count > 8) ||
      bytes.length !== 8 + size * count)
    throw Error('历史记录格式或版本异常')
  const next = new DataView(bytes.buffer, bytes.byteOffset, bytes.length).getUint32(4, true)
  const rows: HistoryRow[] = []
  let cursor = before
  for (let i = 0; i < count; ++i) {
    const v = new DataView(bytes.buffer, bytes.byteOffset + 8 + size * i, size)
    const u32 = (p: number) => v.getUint32(p, true)
    const temp = (p: number) => v.getInt16(p, true) === -32768 ? null : v.getInt16(p, true) / 10
    const rssi = (p: number) => v.getInt8(p) || null
    if (kind === 4) {
      // Keep all uint64 counters exact through JSON, including bridge results.
      const row = { kind, boots: u32(4), peak: temp(8), lostRecords: u32(12) } as Lifetime
      lifeFields.forEach((key, index) => row[key] = v.getBigUint64(16 + index * 8, true).toString())
      rows.push(row)
      continue
    }
    if (crc(new Uint8Array(v.buffer, v.byteOffset, 28)) !== u32(28)) throw Error('历史记录校验失败')
    const stamp = { seq: u32(0), boot: u32(4), seconds: u32(8) }
    // Allow gaps left by torn or dropped records. Unsigned subtraction handles 1 -> UINT32_MAX.
    if (!stamp.seq || (cursor && ((cursor - stamp.seq - 1) >>> 0) >= 0x7fffffff))
      throw Error('历史记录顺序异常')
    cursor = stamp.seq
    if (kind === 2) {
      const online = v.getUint8(21)
      if (online > 100 && online !== 255) throw Error('无线在线率异常')
      rows.push({ ...stamp, kind,
        temp: temp(12), low: temp(14), high: temp(16),
        rssi: rssi(18), weakest: rssi(19), strongest: rssi(20),
        online: online === 255 ? null : online,
        retries: v.getUint16(22, true), disconnects: v.getUint16(24, true), span: v.getUint16(26, true),
      })
    } else {
      const code = v.getUint8(12)
      rows.push({ ...stamp, kind, code, label: historyNames[code] || '未知事件 ' + code,
        mode: v.getUint8(13), flags: v.getUint8(14), rate: v.getUint8(15),
        temp: temp(16), rssi: rssi(18), count: u32(20), can: u32(24) })
    }
  }
  if (next && (!count || kind === 4 || next !== cursor)) throw Error('历史记录游标异常')
  return { version, kind, flags, next, rows }
}
