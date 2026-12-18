import type { CanFrame, Session } from './types.ts'

export const canMetrics = [
  '提交', '成功', '失败', '接收', '接收丢弃', '发送前丢弃', 'ACK 错误', '位错误',
  '格式或填充错误', '总线关闭', '仲裁丢失', '启动失败', '其他总线错误', '总线恢复', 'USB 解析异常', '发送中止',
]
const outcomes = ['发送成功', '发送失败', '只监听拒绝', '队满丢弃', '实时过期', '中止 · 未确认']
type Receipt = {
  seq: number
  id: number
  ext: boolean
  rtr: boolean
  at: number
  text: string
  state: 'pending' | 'ok' | 'failed' | 'unknown'
}
export function newCanState() {
  return {
    ready: false,
    written: 0, pending: 0, ok: 0, failed: 0, unknown: 0,
    recent: [] as Receipt[],
    counters: [] as number[],
    updated: 0,
    stale: false,
  }
}
export type CanState = ReturnType<typeof newCanState>

export function hasReceipts(s: Pick<Session,'config'|'status'|'remote'|'peer'|'sim'>) {
  if (s.sim) return true
  const supports = (fw?: string) => {
    const v = fw?.match(/^2\.(\d+)\.(\d+)$/)
    return !!v && (+v[1] > 0 || +v[2] >= 5)
  }
  return !!s.status?.viaUSB && supports(s.status.fw) && (s.config?.mode === 6 ||
    (s.config?.mode === 4 && s.config.usbEnd && s.peer?.mode === 4 && !s.peer.usbEnd && supports(s.remote?.fw)))
}

// One tracker per serial connection. Never hold the serial write queue awaiting a CAN interrupt.
export class CanTracker {
  seq = Math.floor(Math.random() * 65535)
  pending = new Map<number, Receipt>()
  query?: { seq: number; at: number }

  next() {
    do { this.seq = this.seq % 65535 + 1 } while (this.pending.has(this.seq) || this.query?.seq === this.seq)
    return this.seq
  }
  track(view: CanState, f: CanFrame, now = Date.now()) {
    if (this.pending.size >= 1024) throw Error('等待 CAN 回执的报文过多，请稍后再试')
    const seq = this.next()
    view.recent.unshift({ seq, id: f.id, ext: f.ext, rtr: f.rtr, at: now, text: '等待回执', state: 'pending' })
    if (view.recent.length > 64) view.recent.pop()
    this.pending.set(seq, view.recent[0])
    view.pending++
    return seq
  }
  finish(view: CanState, seq: number, state: 'ok'|'failed'|'unknown', text: string) {
    const entry = this.pending.get(seq)
    if (!entry) return
    this.pending.delete(seq)
    view.pending--
    view[state]++
    entry.text = text
    entry.state = state
  }
  receipt(view: CanState, seq: number, b: Uint8Array) {
    if (b.length !== 1 || b[0] >= outcomes.length) return
    this.finish(view, seq, b[0] === 0 ? 'ok' : b[0] === 5 ? 'unknown' : 'failed', outcomes[b[0]])
  }
  stats(view: CanState, seq: number, b: Uint8Array) {
    if (seq !== this.query?.seq || b.length !== canMetrics.length * 4) return
    const data = new DataView(b.buffer, b.byteOffset, b.byteLength)
    view.counters = canMetrics.map((_, i) => data.getUint32(i * 4, true))
    view.updated = Date.now()
    view.stale = false
    this.query = undefined
  }
  expire(view: CanState, now = Date.now()) {
    for (const [id, entry] of this.pending)
      if (now - entry.at >= 3000) this.finish(view, id, 'unknown', '超时 · 未确认')
    if (this.query && now - this.query.at >= 2000) {
      this.query = undefined
      view.stale = true
    }
  }
  stop(view: CanState) {
    for (const id of this.pending.keys()) this.finish(view, id, 'unknown', '会话中断 · 未确认')
    this.query = undefined
    view.ready = false
    view.stale = !!view.updated
  }
}
