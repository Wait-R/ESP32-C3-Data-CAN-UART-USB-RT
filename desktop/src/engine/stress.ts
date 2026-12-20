import { Integrity } from '../data.ts'
import { fileLimits } from './file.ts'
import type { Session } from './types.ts'

const drainCapMs = 60000

function capacity(s: Session, can: boolean) {
  const c = s.config
  if (can) {
    // Budget 135 wire bits per standard 8-byte frame, including stuffing and intermission.
    const baud = c?.mode === 4 ? s.peer?.can : c?.mode === 6 ? c.can : undefined
    return baud ? baud * 8 / 135 : Infinity
  }
  const limits = fileLimits(s)
  if (!limits) return 9600 / 12 // Unknown M03 peer, allow for 8E2 at the lowest device baud.
  if (c?.mode === 7 && !limits.max) return Infinity
  return limits.max || s.options.baud / 12
}

export class StressRun extends Integrity {
  readonly start: number
  readonly receiver: string
  readonly period: number
  readonly packetMs: number
  private stopped?: number
  private end?: number
  private deadline?: number
  private lastRx?: number
  private disconnects = 0
  private reconnection = 0
  private writeFailed = false
  private phase: 'sending' | 'draining' | 'complete' | 'timeout' | 'interrupted' = 'sending'

  constructor(source: Session, dest: Session, options: {can:boolean; length:number; period:number}, now = performance.now()) {
    const {can, length, period} = options
    const seven = [source, dest].some(d => d.options.bits === 7 || d.config?.bits === 7 || d.peer?.bits === 7)
    super(can ? 8 : length, can, seven)
    this.start = now
    this.receiver = dest.path
    this.period = period
    const speed = Math.min(capacity(source, can), capacity(dest, can))
    this.packetMs = this.length * 1000 / speed
  }

  get receiving() { return this.end === undefined }
  private get pending() { return Math.max(0, this.sent - this.valid - this.damaged) }

  stop(now = performance.now()) {
    if (this.stopped !== undefined) return
    this.stopped = now
    this.phase = 'draining'
    const packets = this.pending + Number(this.writing)
    this.deadline = now + Math.min(drainCapMs, 1500 + Math.ceil(packets * this.packetMs))
    this.poll(now)
  }

  interrupt(now = performance.now()) {
    if (!this.receiving) return
    this.stopped ??= now
    this.end = now
    this.phase = 'interrupted'
  }

  poll(now = performance.now()) {
    if (this.phase !== 'draining') return
    if (!this.writing && !this.pending) {
      this.phase = 'complete'
      this.end = now
    } else if (this.deadline !== undefined && now >= this.deadline) {
      this.phase = 'timeout'
      this.end = this.deadline
    }
  }

  written(ok: boolean, now = performance.now()) {
    this.poll(now)
    if (!this.receiving) return
    this.writing = false
    if (ok) this.sent++
    else this.writeFailed = true
    this.poll(now)
  }

  receive(bytes: Uint8Array, now = performance.now()) {
    this.poll(now)
    if (!this.receiving) return
    const prev = this.valid
    this.push(bytes)
    if (this.valid !== prev) {
      if (this.lastRx !== undefined && now-this.lastRx > Math.max(1000, this.period*5, this.packetMs*5)) {
        this.disconnects++
        this.reconnection = Math.round(now-this.lastRx)
      }
      this.lastRx = now
    }
    this.poll(now)
  }

  snapshot(now = performance.now()) {
    this.poll(now)
    const elapsedMs = (this.end ?? now) - this.start
    const sendMs = (this.stopped ?? now) - this.start
    return {
      phase: this.phase, receiver: this.receiver, can: this.can, seven: this.seven,
      packetBytes: this.length, periodMs: this.period, sent: this.sent, valid: this.valid,
      writing: this.writing, writeFailed: this.writeFailed,
      inFlight: this.receiving ? this.pending : 0,
      timedOut: this.phase === 'timeout' ? this.pending : 0,
      interrupted: this.phase === 'interrupted' ? this.pending : 0,
      damaged: this.damaged, corrupt: this.corrupt, duplicate: this.duplicate,
      reordered: this.reordered, skipped: this.skipped,
      sendMs, elapsedMs, drainMs: elapsedMs - sendMs, drainCapMs,
      drainLimitMs: this.deadline === undefined ? 0 : this.deadline - (this.stopped ?? now),
      bytesPerSecond: this.valid * this.length * 1000 / Math.max(1, elapsedMs),
      disconnects: this.disconnects, reconnection: this.reconnection,
    }
  }
}
