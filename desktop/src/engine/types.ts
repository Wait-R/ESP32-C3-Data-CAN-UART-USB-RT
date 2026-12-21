export type SerialOptions = { baud: number; bits: number; stop: number; parity: 'none' | 'even' | 'odd' }
export type Port = { path: string; vid?: number; pid?: number; serial?: string; product?: string }
export type Config = SerialOptions & {
  name: string
  mode: number
  usbEnd: boolean
  can: number
  listen: boolean
  usb: 'raw' | 'packet'
  radio: 'auto' | 'fast' | 'balanced' | 'long'
  reliable: boolean
  enc: boolean
  led: number
  resistor: number
  warn: number
  protect: number
  resume: number
}
export type CanFrame = { id: number; ext: boolean; rtr: boolean; dlc: number; data: number[] }
export type RadioStatus = {
  active: Config['radio'] | null
  target: Config['radio'] | null
  saved: Config['radio']
  powered: boolean
  retrying: boolean
  wiredFault: boolean
  fallback: boolean
  pending: boolean
  retained: boolean
  mismatch: boolean
}
export type Status = {
  mac: string
  peer: string
  binding: number
  linked: boolean
  pairing: boolean
  temp: number | null
  peak: number | null
  hot: boolean
  alarm: boolean
  rssi: number
  uptime: number
  fw: string
  rx: number
  tx: number
  drops: number
  retries: number
  errors: number
  disconnects: number
  history: string[]
  password: boolean
  viaUSB?: boolean
  radioRunning?: boolean
  radio?: RadioStatus
}
export type Test = {
  kind: 'range' | 'speed'
  tx: number
  rx: number
  lost: number
  retries: number
  disconnects: number
  rssi: number
  rtt: number
  maxRtt: number
  elapsed: number
  rate: number
  reconnect: number
  localRadio?: RadioStatus
  remoteRadio?: RadioStatus
}
export type Session = {
  can: import('./can.ts').CanState
  path: string
  label: string
  state: 'connecting' | 'open' | 'lost'
  options: SerialOptions
  mode: 'data' | 'config' | 'test'
  sim: boolean
  pausedBy?: string
  requiresConfig: boolean
  testNeedsApply: boolean
  config: Config | null
  peer: Config | null
  status: Status | null
  remote: Status | null
  tx: number
  rx: number
  events: { time: number; text: string }[]
  test: Test | null
}
// Keep UI, page/HTTP scripts and the standalone simulator aligned with the
// one- and two-configuration branches in the firmware's APPLY handler.
export function validateChange(current: Config, bound: boolean, local: Config, peer?: Config) {
  if (!peer) {
    if (bound && local.enc !== current.enc) throw Error('已绑定设备需同时修改两端加密设置')
    return
  }
  if (local.mode !== peer.mode || local.enc !== peer.enc ||
      ([3, 4].includes(local.mode) && local.usbEnd === peer.usbEnd))
    throw Error('请检查两端路径、USB 方向和加密开关是否匹配')
}

export const defaultConfig = (): Config => ({
  name: 'C3Link',
  mode: 1,
  usbEnd: true,
  baud: 115200,
  bits: 8,
  stop: 1,
  parity: 'none',
  can: 500000,
  listen: false,
  usb: 'raw',
  radio: 'auto',
  reliable: true,
  enc: true,
  led: 20,
  resistor: 15000,
  warn: 75,
  protect: 85,
  resume: 65,
})
