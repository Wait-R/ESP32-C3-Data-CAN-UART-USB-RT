import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import {
  Decoder,
  encode,
  op,
  gate,
  pack,
  snapshot,
  packCan,
  unpackCan,
  crc,
  uart7,
  Uart7Decoder,
} from '../../desktop/src/engine/codec.ts'
import { defaultConfig } from '../../desktop/src/engine/types.ts'
assert.equal(crc(Buffer.from('123456789')), 0xcbf43926)
const request = Buffer.from(encode(op.enter, 0x3469, gate)).toString('hex')
const response = execFileSync(process.argv[2], [request], { encoding: 'utf8' }).trim().split(/\s+/)
assert.equal(response.length, 2)
const seven = Buffer.from(uart7(Buffer.from(request, 'hex'))).toString('hex')
const serial = Buffer.from(execFileSync(process.argv[2], [seven], { encoding: 'utf8' }), 'hex')
const line = new Uart7Decoder()
const restored = Buffer.concat([line.feed(serial.subarray(0, 13)), line.feed(serial.subarray(13))])
assert.equal(restored.toString('hex'), response[0])
const seen = []
const decoder = new Decoder()
for (const reply of response) {
  const bad = Buffer.from(reply, 'hex')
  bad[bad.length - 1] ^= 255
  for (const v of Buffer.concat([bad, Buffer.from(reply, 'hex')]))
    decoder.feed(Uint8Array.of(v), (kind, id, body) => seen.push({ kind, id, body }))
}
assert.equal(seen.length, 2)
assert.equal(seen[0].id, 0x3469)
assert.equal(seen[0].kind, op.enter | 128)
assert.equal(seen[0].body[0], 0)
assert.equal(seen[1].kind, op.read | 128)
const data = seen[1].body.slice(1)
assert.deepEqual(data.slice(0, 52).fill(0, 38, 40), pack(defaultConfig()))
const { config, status } = snapshot(data)
assert.deepEqual(config, defaultConfig())
assert.equal(status.fw, '2.2.0')
assert.equal(status.temp, null)
assert.equal(status.viaUSB, true)
for (const ext of [false, true])
  for (const rtr of [false, true])
    for (let dlc = 0; dlc <= 8; dlc++) {
      const f = { id: ext ? 0x1fffffff : 2047, ext, rtr, dlc, data: rtr ? [] : Array(dlc).fill(85) }
      assert.deepEqual(unpackCan(packCan(f)), f)
    }
assert.throws(() => pack({ ...defaultConfig(), can: 10000 }))
assert.throws(() => pack({ ...defaultConfig(), warn: 85 }))
console.log('PASS desktop TypeScript -> device C -> desktop, CRC resync, CAN and settings bounds')
