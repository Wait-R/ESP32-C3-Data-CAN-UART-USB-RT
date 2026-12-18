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
    window.injectRx=(path,data)=>emit('serial-rx',{path,data})
    mockIPC(async (cmd,args)=>{
      if(cmd==='serial_list')return window.ports.slice()
      if(cmd==='serial_open'){window.opens.push(args);return}
      if(cmd==='serial_close')return
      if(cmd==='bridge_status')return ''
      if(cmd!=='serial_write')throw Error('Unhandled '+cmd)
      window.writes++
      const fail=window.failTx && args.data[9]===33
      const out=await window.c3pipe(args.path,args.data,fail)
      if(window.hideResult && args.data[9]===33)return
      if(args.data[9]===4 && window.onLeave){
        out[0].push(...window.onLeave)
        window.onLeave=null
      }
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
  await page.exposeFunction('c3pipe', async (path, data, fail) => {
    device.stdin.write((fail ? 'F' : path === 'COM41' ? 'A' : 'B') + Buffer.from(data).toString('hex') + '\n')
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
  const frame = { id: 0x123, ext: false, rtr: false, dlc: 8, data: [0,1,2,3,4,5,6,7] }
  const wire = Array.from(Buffer.from('c37a4c32a55a817e022100000e000008230100000001020304050607b55f550d','hex'))
  const inject = (path,data) => page.evaluate(([p,bytes]) => window.injectRx(p,bytes),[path,data])
  const passive = page.getByLabel('被动接收 C3Link CAN 报文')
  const rows = page.locator('.console tr.rx')
  await call('connect', a, a)
  await inject(a, wire.slice(0,13))
  await inject(a, wire.slice(13))
  await call('route', a, 'can')
  assert.ok(await passive.isChecked())
  await rows.first().waitFor()
  assert.equal(await rows.count(), 1)
  assert.equal(await rows.locator('td').nth(3).textContent(), '123')
  assert.equal(await rows.locator('td').last().textContent(), '00 01 02 03 04 05 06 07')
  const unread = await call('state', a)
  assert.equal(unread.rx, wire.length)
  assert.equal(unread.config, null)
  assert.deepEqual((await call('log', a)).flatMap(r=>r.bytes), wire)
  assert.ok(await page.getByRole('button',{name:'发送',exact:true}).isDisabled())
  await assert.rejects(call('sendCan', a, frame), /已配置/)
  assert.equal(await page.evaluate(() => window.writes), 0)
  console.log('PASS native USB fragmented passive CAN, raw RX counted once, no probe or TX')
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
  await page.locator('.sessions button').filter({hasText:b}).click()
  assert.equal(await passive.isChecked(), false)
  const before = await page.evaluate(() => window.writes)
  await inject(b, wire)
  await passive.check()
  await inject(b, wire.slice(0,13))
  await passive.uncheck()
  await passive.check()
  await inject(b, wire.slice(13))
  await inject(b, wire)
  await rows.first().waitFor()
  assert.equal(await rows.count(), 1)
  assert.equal((await call('state', b)).rx, 3*wire.length)
  assert.equal(await page.evaluate(() => window.writes), before)
  console.log('PASS generic serial opt-in, fragments reset on toggle, no probe')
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
  await call('enter', a)
  await call('setParams', a, {mode:4,usbEnd:true}, {mode:4,usbEnd:false,listen:false})
  await call('exit', a)
  const remoteTicket = await call('sendCan',a,frame)
  assert.ok(remoteTicket>0)
  await call('queryCan',a)
  const remoteView=await call('canStatus',a)
  assert.equal(remoteView.ok,1)
  assert.equal(remoteView.recent[0].seq,remoteTicket)
  assert.deepEqual(remoteView.counters.slice(0,3),[1,1,0])
  console.log('PASS desktop M04 ticket and remote controller counters through both C nodes')
  await call('enter', a)
  await call('setParams', a, {mode:6,listen:false})
  const beforeLeave = (await call('state', a)).rx
  await page.evaluate(bytes => { window.onLeave=bytes }, wire)
  await call('exit', a)
  assert.equal((await call('state', a)).rx - beforeLeave, 14)
  assert.deepEqual((await call('log', a)).at(-1).frame, frame)
  console.log('PASS CAN received immediately after LEAVE in the same USB stream')
  await page.locator('.sessions button').filter({hasText:a}).click()
  assert.equal(await passive.count(), 0)
  const rx = (await call('state', a)).rx
  const malformed = wire.slice()
  malformed[12]=0
  malformed[13]=4
  await inject(a, [...malformed,...wire])
  await rows.nth(2).waitFor()
  assert.equal(await rows.count(), 3)
  assert.equal((await call('state', a)).rx-rx, 14)
  assert.deepEqual((await call('log', a)).at(-1).frame, frame)
  console.log('PASS confirmed M06 keeps its CAN payload accounting and script decoding')
  const txBefore=(await call('state',a)).tx
  const seq=await call('sendCan',a,frame)
  assert.ok(seq>0)
  await call('queryCan',a)
  const view=await call('canStatus',a)
  assert.deepEqual([view.written,view.ok,view.failed,view.pending],[1,1,0,0])
  assert.equal(view.recent[0].seq,seq)
  assert.deepEqual(view.counters.slice(0,3),[1,1,0])
  assert.equal((await call('state',a)).tx-txBefore,14)
  assert.equal((await call('state',a)).rx-rx,14)
  await page.locator('.results .ok').first().waitFor()
  await page.locator('.results .device summary').click()
  await page.locator('.metrics').waitFor()
  await page.evaluate(()=>{window.failTx=true})
  await call('sendCan',a,frame)
  await call('queryCan',a)
  await page.locator('.results .failed').first().waitFor()
  const failed=await call('canStatus',a)
  assert.equal(failed.failed,1)
  assert.equal(failed.counters[6],1)
  assert.deepEqual(failed.counters.slice(0,3),[2,1,1])
  assert.equal((await call('state',a)).rx-rx,14)
  if(process.env.C3_SHOTS)await page.screenshot({path:process.env.C3_SHOTS+'/results.png',fullPage:true})
  await page.evaluate(()=>{window.hideResult=true;window.failTx=false})
  await call('sendCan',a,frame)
  assert.equal((await call('canStatus',a)).pending,1)
  await page.evaluate(()=>window.drop('COM41'))
  const interrupted=await call('canStatus',a)
  assert.equal(interrupted.unknown,1)
  assert.equal(interrupted.ready,false)
  console.log('PASS M06 receipt, live counters, traffic isolation and lost-port cancellation')
  await call('disconnect', a)
  await call('disconnect', b)
  assert.deepEqual(errors, [])
  console.log('PASS fragmented 7-bit management, switching UART options, reconnect without gate')
} finally {
  device.stdin.end()
  await browser?.close()
  await server.close()
}
