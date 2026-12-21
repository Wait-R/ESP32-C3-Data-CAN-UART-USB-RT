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
import { hasHistory } from '../src/engine/history.ts'
import { encode, op, hasRadioStatus } from '../src/engine/codec.ts'

const adapter = process.env.C3_NODES || fileURLToPath(new URL('../../.build/nodes.exe', import.meta.url))
const fixture = await build({
  bundle: true,
  write: false,
  format: 'iife',
  stdin: {
    resolveDir: process.cwd(),
    contents: `
    import {mockIPC,mockWindows} from '@tauri-apps/api/mocks'
    import {emit} from '@tauri-apps/api/event'
    import {encode} from './src/engine/codec.ts'
    window.isTauri=true
    mockWindows('main')
    window.opens=[]
    window.writes=0
    window.saved=[]
    window.kinds=[]
    window.ports=[{path:'COM41',serial:'USB-A',vid:0x303a,pid:0x1001},
                  {path:'COM42',serial:'UART-B',vid:0x1234,pid:2}]
    window.drop=path=>emit('serial-lost',{path,error:'unplugged'})
    window.injectRx=(path,data)=>emit('serial-rx',{path,data})
    mockIPC(async (cmd,args)=>{
      if(cmd==='serial_list')return window.ports.slice()
      if(cmd==='serial_open'){window.opens.push(args);return}
      if(cmd==='serial_close')return
      if(cmd==='save_file'){
        window.saved.push(JSON.parse(new TextDecoder().decode(Uint8Array.from(atob(args.data), c=>c.charCodeAt(0)))))
        return args.name
      }
      if(cmd==='bridge_status')return ''
      if(cmd!=='serial_write')throw Error('Unhandled '+cmd)
      window.writes++
      const kind=args.data[0]===0xc3 ? args.data[9] : ((args.data[18]&15)<<4)|(args.data[19]&15)
      window.kinds.push(kind)
      if(window.dropOnBytes && kind===32){
        window.dropOnBytes=false
        await window.drop(args.path)
        return
      }
      const fail=window.failTx && args.data[9]===33
      const id=args.data[10]|(args.data[11]<<8)
      if(kind===16 && window.staleBinding){
        window.staleBinding=false
        const body=Uint8Array.from(args.data.slice(14,-4))
        body[16]^=1
        args.data=[...encode(kind,id,body)]
      }
      const out=await window.c3pipe(args.path,args.data,fail)
      if(kind===2 && window.peerOffline){
        const body=Uint8Array.from(out[0].slice(14,14+141))
        body[1+52+12]&=~1
        out[0]=[...encode(0x82,id,body)]
      }
      if(kind===2 && window.legacy){
        window.legacy=false
        const body=Uint8Array.from(out[0].slice(14,-4))
        body[1+52+18]=0x21
        out[0]=[...encode(0x82,id,body)]
      }
      if(kind===15 && window.radioFixture)
        out[0]=[...encode(0x8f,id,Uint8Array.of(0,2,3,9,3,0,1,119,0))]
      if(kind===16 && window.halfReply){
        window.halfReply=false
        out[args.path==='COM41'?0:1].length=args.path==='COM41'?14:29
      }
      if(window.loseReply===kind){window.loseReply=undefined;return}
      if(window.hideResult && args.data[9]===33)return
      if(kind===4 && window.onLeave){
        out[args.path==='COM41'?0:1].push(...window.onLeave)
        window.onLeave=null
      }
      if(kind===4 && window.earlyBytes){
        const data=window.earlyBytes
        window.earlyBytes=null
        setTimeout(()=>window.injectRx(args.path,data),125)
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
  // The port list is read-only from the script's perspective. Enumerate new
  // hardware through the same IPC channel that production uses.
  const button=name=>page.getByRole('button',{name,exact:true}).first()
  await button('打开 COM41').waitFor()
  await page.evaluate(()=>{
    localStorage.setItem('c3.port','COM9')
    localStorage.setItem('c3.serial.COM9',JSON.stringify({baud:57600,bits:7,parity:'even',stop:2}))
  })
  await page.reload()
  await button('打开 COM41').waitFor()
  await page.evaluate(()=>window.ports.push({path:'COM9'}))
  await button('刷新').click()
  await button('打开 COM9').waitFor()
  await button('主机串口参数 57600 · 7E2').waitFor()
  await page.locator('main article .port').filter({hasText:'SIM-A'}).click()
  await page.evaluate(()=>{window.ports.length=2})
  await button('刷新').click()
  await button('打开 SIM-A').waitFor()
  assert.deepEqual(await page.evaluate(()=>window.C3.devices()),[])
  console.log('PASS late enumeration, recent serial settings and explicit selection')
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
  await page.evaluate(()=>{window.legacy=true})
  await assert.rejects(call('enter',a),/2\.2\.0/)
  assert.equal((await call('state',a)).requiresConfig,true)
  assert.deepEqual(await page.evaluate(()=>window.kinds),[1,2])
  console.log('PASS older READ version refuses further configuration and polls')
  const initial = await call('enter', a)
  const modern=hasRadioStatus(initial.status.fw)
  if(process.env.C3_EXPECT_FW)assert.equal(initial.status.fw,process.env.C3_EXPECT_FW)
  if(modern){
    assert.ok(initial.status.radio.powered && initial.remote.radio.powered)
    assert.equal(initial.status.radio.saved,'auto')
    assert.ok(initial.status.radio.active && initial.remote.radio.active)
  }else{
    assert.equal(initial.status.radio,undefined)
    assert.ok(!await page.evaluate(()=>window.kinds.includes(15)))
  }
  console.log('PASS firmware '+initial.status.fw+' radio readback and request compatibility')
  assert.equal(initial.status.viaUSB, true)
  assert.equal(initial.peer.baud, 115200)
  assert.equal(initial.remote.mac, initial.status.peer)
  await call('route',a,'home')
  await page.evaluate(()=>{window.radioFixture=true})
  await call('query',a)
  for (const text of ['预设 远距离','实际 均衡','已回退均衡','无线重试中','有线故障','变更待确认','保留记录，等待对端补确认','两端路径不匹配，请核对模式和 USB 方向'])
    await page.getByText(text,{exact:true}).first().waitFor()
  await page.evaluate(()=>{window.radioFixture=false})
  await call('query',a)
  await call('route',a,'can')
  console.log('PASS live dashboard radio fault, fallback and retained decisions from IPC')
  const history = hasHistory(initial.status.fw)
  const samePair=await page.evaluate(()=>window.writes)
  await assert.rejects(call('setParams',a,{enc:false}),/加密/)
  await assert.rejects(call('setParams',a,{mode:5},{mode:6}),/路径/)
  assert.equal(await page.evaluate(()=>window.writes),samePair)
  console.log('PASS invalid single-end encryption and M05/M06 pair rejected before serial write')
  if (history) {
    const local = await call('history',a,4)
    const remote = await call('history',a,4,1)
    assert.equal(local.mac, initial.status.mac)
    assert.equal(remote.mac, initial.remote.mac)
    assert.equal(local.flags, 1)
    assert.equal(remote.flags, 1)
    assert.ok(local.rows[0].boots >= 1)
    assert.equal(typeof remote.rows[0].rxBytes,'string')
    for(const kind of [1,2,3]){
      const page=await call('history',a,kind,1)
      assert.equal(page.kind,kind)
      assert.ok(page.rows.length<=8)
    }
    console.log('PASS local and remote history pages read through the C pair')
    await call('route',a,'log')
    await page.getByLabel('历史记录来源').selectOption({label:'对端'})
    await button('导出已读 JSON').click()
    await page.waitForFunction(()=>window.saved.length===1)
    const online=await page.evaluate(()=>window.saved[0])
    assert.equal(online.mac,initial.remote.mac)
    assert.equal(online.offline,false)
    await page.evaluate(()=>{window.peerOffline=true})
    assert.equal((await call('query',a)).remote,null)
    await page.getByText(/离线快照/).waitFor()
    assert.ok(await button('读取最新').isDisabled())
    await button('导出已读 JSON').click()
    await page.waitForFunction(()=>window.saved.length===2)
    assert.deepEqual(await page.evaluate(()=>window.saved[1]),{...online,offline:true})
    await page.evaluate(()=>{window.peerOffline=false})
    await call('query',a)
    await page.getByText(/离线快照/).waitFor({state:'hidden'})
    await button('导出已读 JSON').click()
    await page.waitForFunction(()=>window.saved.length===3)
    assert.deepEqual(await page.evaluate(()=>window.saved[2]),online)
    await call('route',a,'can')
    console.log('PASS peer READ fallback and reconnect preserve JSON identity, exact history and read time')
    await page.evaluate(()=>{window.staleBinding=true})
    await assert.rejects(call('history',a,4,1),/绑定设备已改变/)
    assert.equal((await call('state',a)).requiresConfig,true)
    await call('enter',a)
    await page.evaluate(()=>{window.halfReply=true})
    await assert.rejects(call('history',a,4),/超时/)
    assert.ok((await call('state',a)).requiresConfig)
    await call('enter',a)
    console.log('PASS stale wire binding rejected and truncated reply isolated from re-entry')
  } else {
    await assert.rejects(call('history',a,4),/固件/)
    assert.ok(!await page.evaluate(()=>window.kinds.includes(16)))
  }
  await call('exit', a)
  const beforeWrongPort=await page.evaluate(()=>window.writes)
  await assert.rejects(call('send',a,[1]),/仅用于配置/)
  assert.equal(await page.evaluate(()=>window.writes),beforeWrongPort)
  await call('enter',a)
  console.log('PASS M01 management-only native USB rejects business writes')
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
  assert.ok(after.testNeedsApply)
  await assert.rejects(call('startTest',a,'speed'),/先退出配置/)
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
  const prior=await page.evaluate(()=>window.writes)
  for(const invalid of [[256], [1.5], [-1], [null], ['1'], [], '', 1])
    await assert.rejects(call('send',a,invalid),/字节/)
  assert.equal(await page.evaluate(()=>window.writes),prior)
  console.log('PASS invalid byte arrays and empty sends produce no serial writes')
  const payload = [0, 1, 2, 3, 0x4c, 0x4c, 0x7f, 0x40, 0x50]
  await call('send', a, payload)
  assert.deepEqual((await call('log', b)).at(-1).bytes, payload)
  await call('send', b, payload)
  assert.deepEqual((await call('log', a)).at(-1).bytes, payload)
  console.log('PASS production desktop and C pair: USB packet <-> wireless <-> UART, two-end save')
  await page.evaluate(()=>{window.loseReply=2})
  await assert.rejects(call('enter',a),/超时/)
  await call('exit',a)
  assert.equal((await call('state',a)).requiresConfig,true)
  await assert.rejects(call('send',a,payload),/重新确认/)
  await call('enter',a)
  await call('exit',a)
  console.log('PASS missing first READ locks the route until confirmed')
  const second = await call('enter', b)
  assert.equal(second.status.viaUSB, false)
  assert.equal(second.config.bits, 7)
  assert.equal(second.peer.name, '现场主机')
  if (history) {
    assert.equal((await call('history',b,4,1)).mac,initial.status.mac)
    console.log('PASS fragmented 7-bit remote lifetime snapshot')
    await page.evaluate(()=>{window.halfReply=true})
    await assert.rejects(call('history',b,4),/超时/)
    assert.ok((await call('state',b)).requiresConfig)
    await call('enter',b)
    console.log('PASS truncated UART7 header and odd nibble do not poison the next session')
  }
  const raw7=[0x49,0x57,0,0x40,0x50,0x7f]
  await page.evaluate(data=>{window.onLeave=data},raw7)
  await call('exit',b)
  assert.deepEqual((await call('log',b)).at(-1).bytes,raw7)
  await call('enter',b)
  console.log('PASS fragmented seven-bit LEAVE followed by raw data in the same read')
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
  assert.ok((await call('state',b)).requiresConfig)
  await assert.rejects(call('send',b,payload),/重新确认/)
  assert.equal(await page.evaluate(() => window.writes), n)
  await call('enter', a)
  if(modern){
    await call('setParams',a,{radio:'balanced'},{radio:'balanced'})
    const saved=await call('state',a)
    assert.equal(saved.status.radio.saved,'balanced')
    assert.equal(saved.remote.radio.saved,'balanced')
    assert.ok(saved.testNeedsApply)
    await assert.rejects(call('startTest',a,'speed'),/先退出配置/)
    await call('exit',a)
    await call('enter',a)
    await call('startTest',a,'speed')
    const live=await call('state',a)
    assert.equal(live.test.localRadio.active,'balanced')
    assert.equal(live.test.remoteRadio.active,'balanced')
    assert.ok(live.test.rate>0)
    await call('stopTest',a)
    console.log('PASS dual actual radio rates during throughput test and apply-before-test guard')
  }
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
  await call('enter',b)
  assert.equal((await call('state',a)).pausedBy,b)
  await assert.rejects(call('sendCan',a,frame),/暂停/)
  await call('setParams',b,{mode:3,usbEnd:false},{mode:3,usbEnd:true,usb:'raw'})
  await call('exit',b)
  assert.equal((await call('state',a)).requiresConfig,true)
  const revoked=await page.evaluate(()=>window.writes)
  await call('queryCan',a)
  await assert.rejects(call('sendCan',a,frame),/重新确认/)
  assert.equal(await page.evaluate(()=>window.writes),revoked)
  console.log('PASS M04 to M03 from B revokes stale CAN writes and stats on A')
  await call('enter',a)
  await call('exit',a)
  await page.evaluate(()=>{
    const C=window.C3, path='COM41'
    C.cmd('state',[],path).config.mode=6
    C.cmd('peer',[],path).mac='invalid'
    C.cmd('status',[],path).radio.saved='invalid'
    const off=C.on((s,dir,bytes)=>{ if(s.path===path){ s.config.mode=6; bytes.fill(99) }})
    window.off=off
  })
  await call('send',a,[1,2,3])
  await page.evaluate(()=>window.off())
  assert.equal((await call('state',a)).config.mode,3)
  assert.equal((await call('peer',a)).mac,initial.remote.mac)
  assert.notEqual((await call('status',a)).radio.saved,'invalid')
  assert.deepEqual((await call('log',b)).at(-1).bytes,[1,2,3])
  await assert.rejects(call('sendCan',a,frame),/已配置/)
  console.log('PASS script drafts, nested fields and traffic callbacks cannot alter the confirmed route')
  await page.evaluate(()=>{window.loseReply=1})
  const waiting=assert.rejects(call('enter',a),/超时/)
  await page.waitForFunction(()=>window.C3.cmd('state',[],'COM42').pausedBy==='COM41')
  assert.equal((await call('state',a)).requiresConfig,true)
  await assert.rejects(call('send',b,[9]),/暂停/)
  await waiting
  const frozen=await page.evaluate(()=>window.writes)
  for(const path of [a,b])await assert.rejects(call('send',path,[4,5,6]),/重新确认/)
  assert.equal(await page.evaluate(()=>window.writes),frozen)
  console.log('PASS ENTER pauses both endpoints before its reply and loses no TX to an unknown session')
  await call('enter',a)
  await call('exit',a)
  await call('enter',b)
  const beforeReboot=(await call('state',a)).rx
  const writesAtReboot=await page.evaluate(()=>window.writes)
  device.stdin.write('X\n')
  assert.equal((await lines.next()).value,' ')
  await page.waitForFunction(()=>window.C3.cmd('state',[],'COM42').requiresConfig,undefined,{timeout:8500})
  await page.waitForTimeout(3400)
  assert.equal((await call('state',a)).rx,beforeReboot)
  assert.equal(await page.evaluate(()=>window.writes),writesAtReboot+1)
  assert.equal(await page.evaluate(()=>window.kinds.at(-1)),2)
  console.log('PASS UART adapter survives reboot, protected poll emits no UART traffic and stops on loss')
  await call('enter',a)
  await page.evaluate(()=>{window.loseReply=4})
  await assert.rejects(call('exit',a),/超时/)
  const stopped=await page.evaluate(()=>window.writes)
  const remoteRx=(await call('state',b)).rx
  await page.waitForTimeout(3400)
  await assert.rejects(call('send',a,payload),/重新确认/)
  assert.equal(await page.evaluate(()=>window.writes),stopped)
  assert.equal((await call('state',b)).rx,remoteRx)
  console.log('PASS lost LEAVE reply stops polling and transparent UART contamination')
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
  const canWrites=()=>page.evaluate(()=>window.kinds.filter(k=>k===33).length)
  const sentBefore=await canWrites()
  for(const invalid of [{ext:'true'},{rtr:0},{dlc:1},{rtr:true},{data:[255,0,1,2,3,4,5,-1]}]){
    await assert.rejects(call('sendCan',a,{...frame,...invalid}),/CAN 帧参数无效/)
  }
  assert.equal(await canWrites(),sentBefore)
  assert.equal((await call('canStatus',a)).written,0)
  console.log('PASS invalid script CAN arguments return no ticket and write no frame')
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
  const lostWrites=await page.evaluate(()=>window.writes)
  await page.waitForFunction(()=>window.C3.cmd('state',[],'COM41').state==='open')
  const reconnected=await call('state',a)
  assert.deepEqual([reconnected.config,reconnected.peer,reconnected.status,reconnected.remote],[null,null,null,null])
  assert.ok(reconnected.requiresConfig)
  await assert.rejects(call('sendCan',a,frame),/重新确认/)
  await assert.rejects(call('send',a,payload),/重新确认/)
  await call('queryCan',a)
  assert.equal(await page.evaluate(()=>window.writes),lostWrites)
  await inject(a,wire)
  assert.equal((await call('state',a)).rx-reconnected.rx,wire.length)
  await page.evaluate(()=>{window.hideResult=false})
  const restored=await call('enter',a)
  assert.equal(restored.requiresConfig,false)
  if(modern)assert.equal(restored.status.radio.powered,false)
  if (history) {
    const view=await call('history',a,4)
    assert.ok(BigInt(view.rows[0].canFailed)>=1n)
    const errors=(await call('history',a,3)).rows
    for(const code of [19,25])assert.ok(errors.some(r=>r.code===code && r.mode===6 && r.can===500000 && r.count>=1))
    const before=await page.evaluate(()=>window.writes)
    await assert.rejects(call('history',a,1,1),/对端/)
    await assert.rejects(call('history',a,2,false),/参数/)
    assert.equal(await page.evaluate(()=>window.writes),before)
    console.log('PASS M06 failed CAN reaches fault history and lifetime totals, unavailable remote and bad target stay passive')
  }
  await call('exit',a)
  assert.ok(await call('sendCan',a,frame)>0)
  console.log('PASS reconnect invalidates routes and keeps passive RX until configuration refresh')
  for(const [mode,usb] of [[5,'raw'],[5,'packet'],[7,'raw'],[7,'packet']]){
    await call('enter',a)
    await call('setParams',a,{mode,usb})
    const start=(await call('state',a)).rx
    const msg=[0,0x40,0x50,0xc3,0x7a,0x4c,0x32,0xff]
    const tx=usb==='packet'?[...encode(op.bytes,0,Uint8Array.from(msg))]:msg
    await page.evaluate(data=>{window.onLeave=data;window.earlyBytes=data},tx)
    await call('exit',a)
    assert.equal((await call('state',a)).rx-start,2*msg.length)
    assert.deepEqual((await call('log',a)).slice(-2).map(row=>row.bytes),[msg,msg])
  }
  console.log('PASS M05/M07 raw and packet RX at the LEAVE boundary and 125 ms later')
  const fragmentCount=()=>page.evaluate(()=>window.kinds.filter(k=>k===32).length)
  const beforeDrop=await fragmentCount()
  await page.evaluate(()=>{window.dropOnBytes=true})
  await assert.rejects(call('send',a,Array(1900).fill(0x55)),/设备已断开/)
  assert.equal(await fragmentCount(),beforeDrop+1)
  console.log('PASS disconnect stops a multi-fragment write at its first chunk')
  await call('disconnect', a)
  await call('disconnect', b)
  assert.deepEqual(errors, [])
  console.log('PASS fragmented 7-bit management, switching UART options, reconnect without gate')
} finally {
  device.stdin.end()
  await browser?.close()
  await server.close()
}
