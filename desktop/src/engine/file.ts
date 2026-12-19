import type { SerialOptions, Session } from './types.ts'

// Account for the start bit and optional parity. Use the same margin as the
// 80,000 B/s, 921600 8N1 bench run. Individual paths can still need a lower cap.
function byteCapacity(c: SerialOptions) {
  return c.baud / (1 + c.bits + c.stop + Number(c.parity !== 'none'))
}

export function fileLimits(s: Pick<Session, 'status' | 'options' | 'config' | 'peer' | 'sim'>) {
  const { config: c, peer } = s
  const usb = s.status?.viaUSB || s.sim
  if (usb && c?.mode === 7) return { automatic: 0, max: 0, source: 'USB 本机回环' }
  let capacity = byteCapacity(s.options)
  let source = '主机串口'
  if (c?.mode === 5 && usb) {
    capacity = byteCapacity(c)
    source = '本端 UART1'
  } else if (c?.mode === 3 && c.usbEnd && usb) {
    if (!peer) return null
    capacity = byteCapacity(peer)
    source = '对端 UART1'
  } else if (c?.mode === 1 && peer) {
    capacity = Math.min(capacity, byteCapacity(c), byteCapacity(peer))
    source = '较慢的串口'
  }
  return { automatic: Math.floor(capacity * 125 / 144), max: Math.floor(capacity), source }
}

export function filePlan(limits: ReturnType<typeof fileLimits>, requested: number) {
  if (!limits) throw Error('请先读取对端 UART 参数')
  if (!Number.isSafeInteger(requested) || requested < 0 || (limits.max && requested > limits.max))
    throw Error('请输入有效的文件限速，0 使用自动值')
  const limit = requested || limits.automatic
  // Bound burst size as well as average rate. A slow host never needs to catch up.
  const chunk = limit ? Math.min(4096, Math.max(1, Math.floor(limit / 40))) : 4096
  return { limit, chunk }
}
