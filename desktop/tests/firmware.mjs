// Run after ../device/tests/run.ps1 and npm run build. This test opens no COM ports.
// Only Tauri IPC and board peripherals are substituted. The built Vue engine,
// configuration codec, gate recognition, routing and wireless logic are real.
import assert from 'node:assert/strict'
import { spawn } from 'node:child_process'
import { createInterface } from 'node:readline'
import { fileURLToPath } from 'node:url'
import { build } from 'esbuild'
import { preview } from 'vite'
import { chromium } from 'playwright-core'

const adapter = fileURLToPath(new URL('../../.build/nodes.exe', import.meta.url))
const fixture = await build({
  bundle: true,
  write: false,
  format: 'iife',
  stdin: {
    resolveDir: process.cwd(),
    contents: `
    import {mockIPC,mockWindows} from '@tauri-apps/api/mocks'
    import {emit} from '@tauri-apps/api/event'
    window.isTauri=true
    mockWindows('main')
    window.opens=[]
    window.writes=0
    window.ports=[{path:'COM41',serial:'USB-A',vid:0x303a,pid:0x1001},
                  {path:'COM42',serial:'UART-B',vid:0x1234,pid:2}]
    window.drop=path=>emit('serial-lost',{path,error:'unplugged'})
    mockIPC(async (cmd,args)=>{
      if(cmd==='serial_list')return window.ports.slice()
      if(cmd==='serial_open'){window.opens.push(args);return}
      if(cmd==='serial_close')return
      if(cmd==='bridge_status')return ''
      if(cmd!=='serial_write')throw Error('Unhandled '+cmd)
      window.writes++
      const out=await window.c3pipe(args.path,args.data)
      for(let k=0;k<2;k++){
        const bytes=out[k]
        for(let i=0;i<bytes.length;i+=17)
          await emit('serial-rx',{path:window.ports[k].path,data:bytes.slice(i,i+17)})
      }
    },{shouldMockEvents:true})
  `,
  },
})
const server = await preview({ preview: { host: '127.0.0.1', port: 0 } })
const device = spawn(adapter, ['--pipe'], { windowsHide: true, stdio: ['pipe', 'pipe', 'inherit'] })
const lines = createInterface({ input: device.stdout })[Symbol.asyncIterator]()
let browser
try {
  browser = await chromium.launch({ channel: 'msedge', headless: true })
  const page = await browser.newPage()
  page.setDefaultTimeout(7000)
  const errors = []
  page.on('pageerror', (e) => errors.push(e))
  await page.exposeFunction('c3pipe', async (path, data) => {
    device.stdin.write((path === 'COM41' ? 'A' : 'B') + Buffer.from(data).toString('hex') + '\n')
    const { done, value } = await lines.next()
    assert.equal(done, false)
    return value.split(' ').map((s) => Array.from(Buffer.from(s, 'hex')))
  })
  await page.addInitScript({ content: fixture.outputFiles[0].text })
  await page.goto(server.resolvedUrls.local[0])
  await page.waitForFunction(() => window.C3?.ports().some((p) => p.path === 'COM41'))
  const call = (method, target, ...args) =>
    page.evaluate(
      ([method, target, args]) => window.C3.cmd(method, args, target),
      [method, target, args],
    )
  const a = 'COM41',
    b = 'COM42'
  await call('connect', a, a)
  assert.equal(await page.evaluate(() => window.writes), 0)
  const initial = await call('enter', a)
  assert.equal(initial.status.viaUSB, true)
  assert.equal(initial.peer.baud, 115200)
  assert.equal(initial.remote.mac, initial.status.peer)
  await call(
    'setParams',
    a,
    { mode: 3, usbEnd: true, usb: 'packet', enc: false, name: '现场主机' },
    { mode: 3, usbEnd: false, bits: 7, parity: 'even', baud: 57600, enc: false, name: '远端' },
  )
  const after = await call('query', a)
  assert.equal(after.peer.bits, 7)
  assert.equal(after.peer.name, '远端')
  assert.equal(after.config.name, '现场主机')
  assert.equal(after.config.enc, false)
  await call('exit', a)
  await call('connect', b, b, { bits: 7, baud: 57600, parity: 'even' })
  await assert.rejects(call('state', undefined), /target/)
  const payload = [0, 1, 2, 3, 0x4c, 0x4c, 0x7f, 0x40, 0x50]
  await call('send', a, payload)
  assert.deepEqual((await call('log', b)).at(-1).bytes, payload)
  await call('send', b, payload)
  assert.deepEqual((await call('log', a)).at(-1).bytes, payload)
  console.log('PASS production desktop and C pair: USB packet <-> wireless <-> UART, two-end save')
  const second = await call('enter', b)
  assert.equal(second.status.viaUSB, false)
  assert.equal(second.config.bits, 7)
  assert.equal(second.peer.name, '现场主机')
  await call('setParams', b, { bits: 8, baud: 230400, parity: 'none' }, {})
  await call('exit', b)
  const last = await page.evaluate(() => window.opens.at(-1))
  assert.deepEqual([last.path, last.bits, last.baud, last.parity], [b, 8, 230400, 'none'])
  const n = await page.evaluate(() => window.writes)
  await page.evaluate(() => window.drop('COM42'))
  await page.waitForFunction(
    () => window.opens.length === 4 && window.C3.cmd('state', [], 'COM42').state === 'open',
  )
  assert.equal(await page.evaluate(() => window.writes), n)
  await call('disconnect', a)
  await call('disconnect', b)
  assert.deepEqual(errors, [])
  console.log('PASS fragmented 7-bit management, switching UART options, reconnect without gate')
} finally {
  device.stdin.end()
  await browser?.close()
  await server.close()
}
