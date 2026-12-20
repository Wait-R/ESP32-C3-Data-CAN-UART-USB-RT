import type { CanFrame } from './engine/types'

export type Dir = 'rx' | 'tx'
export type RecordItem = { id: number; time: number; dir: Dir; bytes: Uint8Array; frame?: CanFrame; text?:string }
export const encoder = new TextEncoder()
const hexTable = Array.from({length:256}, (_, i) => i.toString(16).padStart(2, '0').toUpperCase())
export const hex = (v: ArrayLike<number>, space=' ') => Array.from(v, n => hexTable[n]).join(space)
export function unhex(value:string) {
  const text = value.trim().replace(/0x/gi, '').replace(/\s+/g, '')
  if (text.length % 2 || /[^0-9a-f]/i.test(text)) throw Error('HEX 数据应为完整的十六进制字节')
  return Uint8Array.from(text.match(/../g) || [], item => parseInt(item, 16))
}
export function concat(...arrays:Uint8Array[]) {
  const result = new Uint8Array(arrays.reduce((n, a) => n + a.length, 0))
  let i = 0
  for (const a of arrays) { result.set(a,i); i += a.length }
  return result
}

export const sums = ['无校验', 'CRC-8 / SMBUS', 'CRC-16 / MODBUS · LE', 'CRC-32 / ISO-HDLC · LE', 'SUM-8', 'XOR-8']
export function checksum(bytes:Uint8Array, method:number) {
  if (!method) return new Uint8Array()
  let crc = method === 2 ? 0xffff : method === 3 ? 0xffffffff : 0
  for (const b of bytes) {
    if (method === 4) { crc += b; continue }
    crc ^= b
    if (method === 5) continue
    for (let i = 0; i < 8; i++) {
      if (method === 1) crc = ((crc << 1) ^ (crc & 128 ? 7 : 0)) & 255
      else crc = (crc >>> 1) ^ ((crc & 1) ? (method === 2 ? 0xa001 : 0xedb88320) : 0)
    }
  }
  if (method === 3) crc = ~crc
  return Uint8Array.from({length:method === 3 ? 4 : method === 2 ? 2 : 1}, (_, i) => crc >>> (8*i))
}
export function compose(value:string, binary:boolean, suffix='', method=0) {
  const result = concat(binary ? unhex(value) : encoder.encode(value), encoder.encode(suffix))
  if (!result.length) throw Error('发送内容为空')
  return concat(result, checksum(result, method))
}

export function parseFrame(spec:{id:string; ext:boolean; rtr:boolean; dlc:number; value:string}):CanFrame {
  const { ext, rtr, dlc } = spec
  const id = parseInt(spec.id,16)
  if (!/^(?:0x)?[a-f0-9]{1,8}$/i.test(spec.id) || id > (ext ? 0x1fffffff : 0x7ff))
    throw Error(ext ? '扩展 ID 应为 0 至 1FFFFFFF' : '标准 ID 应为 0 至 7FF')
  const data = rtr ? [] : Array.from(unhex(spec.value))
  if (!Number.isInteger(dlc) || dlc < 0 || dlc > 8 || (!rtr && dlc !== data.length))
    throw Error('DLC 应为 0 至 8，且与数据长度一致')
  return { id, ext, rtr, dlc, data }
}

// Keep immutable payloads out of Vue proxies. Evict whole records and compact in batches.
export class Capture {
  private list: RecordItem[] = []
  private head = 0
  private seq = 0
  size = 0
  dropped = 0
  private maxBytes:number
  private maxRecords:number
  private decoder={rx:new TextDecoder(),tx:new TextDecoder()}
  constructor(maxBytes=8*1024*1024,maxRecords=30000) {
    this.maxBytes=maxBytes
    this.maxRecords=maxRecords
  }
  add(dir:Dir, bytes:Uint8Array, frame?:CanFrame, time=Date.now()) {
    const text=frame?undefined:this.decoder[dir].decode(bytes,{stream:true})
    this.list.push({id:++this.seq,time,dir,bytes:bytes.slice(),frame,text})
    this.size += bytes.length
    while (this.size > this.maxBytes || this.count > this.maxRecords) {
      this.size -= this.list[this.head++].bytes.length
      this.dropped++
    }
    if (this.head >= 2048 || this.head > this.count) {
      this.list = this.list.slice(this.head)
      this.head = 0
    }
  }
  get count() { return this.list.length - this.head }
  items(n=this.count) { return this.list.slice(Math.max(this.head, this.list.length - n)) }
  clear() {
    this.head = this.dropped = this.size = this.seq = 0
    this.list = []
    this.decoder.rx.decode()
    this.decoder.tx.decode()
  }
}
export function saveTrace(list:RecordItem[],dir:Dir) {
  const rows = list.filter(item=>item.dir===dir && !item.frame)
  if (!rows.length) throw Error('当前方向没有可保存的串口数据')
  return JSON.stringify({version:1,dir,rows:rows.map(r=>[r.time-rows[0].time, hex(r.bytes,'')])})
}
export function loadTrace(json:string) {
  const data = JSON.parse(json)
  if (data?.version !== 1 || !Array.isArray(data.rows) || data.rows.length < 1 || data.rows.length>30000)
    throw Error('不是受支持的回放记录')
  let prev=0, size=0
  const result:{time:number;bytes:Uint8Array}[] = []
  for (const [time, text] of data.rows) {
    if (!Number.isSafeInteger(time) || time<prev || typeof text !== 'string') throw Error('回放记录格式有误')
    const bytes = unhex(text)
    size += bytes.length
    if (!bytes.length || size>8*1024*1024) throw Error('回放记录无效或超过 8 MiB')
    result.push({time,bytes})
    prev=time
  }
  return result
}

export const widths = { Uint8:1, Int8:1, Uint16:2, Int16:2, Uint32:4, Int32:4, Float32:4, Float64:8 }
export type Parser = {type:keyof typeof widths; little:boolean; stride:number; offset:number}
export function checkParser(p:Parser) {
  if (![p.offset,p.stride].every(Number.isInteger) || p.offset<0 || p.stride>65536 || p.offset+widths[p.type]>p.stride)
    throw Error('请检查帧长与偏移，数值须完全位于 1 至 65536 字节的帧内')
}
export class Samples {
  private tail:Uint8Array = new Uint8Array()
  points:number[] = []
  total=0
  push(b:Uint8Array,p:Parser) {
    const bytes = concat(this.tail,b)
    const view = new DataView(bytes.buffer)
    const count=Math.floor(bytes.length/p.stride)
    for (let i=Math.max(0,count-512);i<count;i++) {
      this.points.push(view[('get'+p.type) as 'getUint16'](i*p.stride+p.offset,p.little))
    }
    this.points=this.points.slice(-512)
    this.total+=count
    this.tail=bytes.slice(p.stride*count)
  }
}

// A random run seed generates a deterministic payload for each sequence. UART frames
// resynchronize by magic after dropped bytes. CAN has a 32-bit sequence and 4 payload bytes.
const magic = [0x93,0x43,0x33,0xfe]
const magic7 = [0x13,0x43,0x33,0x7e]
export class Integrity {
  private seed=crypto.getRandomValues(new Uint32Array(1))[0]
  private tail:Uint8Array = new Uint8Array()
  private highest=-1
  private seen=new Map<number,Uint8Array>()
  sent=0
  writing=false
  valid=0
  corrupt=0
  damaged=0
  duplicate=0
  reordered=0
  skipped=0
  readonly length:number
  readonly can:boolean
  readonly seven:boolean
  constructor(length:number,can=false,seven=false) {
    this.length=length
    this.can=can
    this.seven=seven&&!can
  }
  packet(n=this.sent) {
    const bytes = new Uint8Array(this.length)
    if (!this.can) bytes.set(this.seven?magic7:magic)
    if (this.seven) {
      for(let i=0;i<5;i++)bytes[i+4]=(n>>>(i*7))&127
    } else new DataView(bytes.buffer).setUint32(this.can ? 0 : 4,n,true)
    let x=(this.seed ^ n) || 1
    for (let i=this.can ? 4 : this.seven ? 9 : 8;i<bytes.length;i++) {
      x ^= x<<13; x ^= x>>>17; x ^= x<<5
      bytes[i]=this.seven?x&127:x
    }
    return bytes
  }
  private accept(bytes:Uint8Array) {
    const n = this.seven
      ? bytes.subarray(4,9).reduce((acc,v,i)=>acc+(v*2**(i*7)),0)
      : new DataView(bytes.buffer,bytes.byteOffset).getUint32(this.can ? 0 : 4,true)
    // A loopback may arrive before the host write promise resolves.
    if (n>=this.sent+Number(this.writing)) {
      this.corrupt++
      return false
    }
    // Two bits per sequence. A valid retransmission supersedes a damaged copy.
    const key=n>>>16, pos=(n&65535)>>>2, bad=1<<((n&3)*2), good=bad<<1
    if (!this.seen.has(key)) this.seen.set(key,new Uint8Array(16384))
    const block = this.seen.get(key)!
    if (!this.packet(n).every((b,i)=>b===bytes[i])) {
      this.corrupt++
      if (!(block[pos] & (good|bad))) { block[pos]|=bad; this.damaged++ }
      return false
    }
    if (block[pos] & good) { this.duplicate++; return true }
    if (block[pos] & bad) { block[pos]&=~bad; this.damaged-- }
    block[pos]|=good
    if (n<this.highest) this.reordered++
    this.highest=Math.max(n,this.highest)
    this.valid++
    return true
  }
  push(bytes:Uint8Array) {
    if (this.can) {
      if (bytes.length===8) this.accept(bytes)
      else this.corrupt++
      return
    }
    const combined=concat(this.tail,bytes)
    let i=0
    while (i+this.length<=combined.length) {
      if ((this.seven?magic7:magic).every((v,j)=>v===combined[i+j]) && this.accept(combined.subarray(i,i+this.length))) {
        i+=this.length
      } else { i++; this.skipped++ }
    }
    this.tail=combined.slice(i)
  }
}
